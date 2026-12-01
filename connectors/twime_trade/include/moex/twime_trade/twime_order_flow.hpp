#pragma once

#include "moex/twime_trade/twime_session.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace moex::twime_trade {

// Phase 2G: offline application-layer order flow on top of TwimeSession.
//
// The layer builds NewOrderSingle / OrderCancelRequest / OrderReplaceRequest / OrderMassCancelRequest messages,
// allocates ClOrdID values, and tracks request and order state from the inbound responses. It is fail-closed:
// a request whose outcome is not known is never reported as rejected, and new orders are refused while any
// outcome is unknown.

enum class TwimeOrderSide {
    Buy,
    Sell,
};

enum class TwimeOrderTimeInForce {
    Day,
    IOC,
    FOK,
    GTD,
    BOC,
};

enum class TwimeOrderReplaceMode {
    DontChangeOrderQty,
    ChangeOrderQty,
    CheckOrderQtyAndCancelOrder,
    FixStyleReplace,
};

enum class TwimeMassCancelSide {
    AllOrders,
    Buy,
    Sell,
};

struct TwimeNewOrderParams {
    std::int32_t security_id{0};
    TwimeOrderSide side{TwimeOrderSide::Buy};
    std::int64_t price_mantissa{0}; // Decimal5: price * 100000
    std::uint32_t quantity{0};
    TwimeOrderTimeInForce time_in_force{TwimeOrderTimeInForce::Day};
    std::uint64_t expire_date_ns{0}; // required for GTD, must be zero otherwise
    std::int32_t cl_ord_link_id{0};
    std::string account;
};

struct TwimeCancelOrderParams {
    std::int64_t order_id{0};
    std::int32_t security_id{0};
    std::string account;
};

struct TwimeReplaceOrderParams {
    std::int64_t order_id{0};
    std::int32_t security_id{0};
    std::int64_t price_mantissa{0};
    std::uint32_t quantity{0};
    TwimeOrderReplaceMode mode{TwimeOrderReplaceMode::DontChangeOrderQty};
    std::int32_t cl_ord_link_id{0};
    std::string account;
};

struct TwimeMassCancelParams {
    // Absent filters are encoded as the schema null value.
    std::optional<std::int32_t> security_id;
    std::optional<std::int32_t> cl_ord_link_id;
    TwimeMassCancelSide side{TwimeMassCancelSide::AllOrders};
    std::uint8_t security_type_mask{0}; // SecurityTypeSet bits: 0 Future, 1 Option, 2 Multileg
    std::string account;
    std::string security_group;
};

enum class TwimeOrderSubmitStatus {
    Sent,
    SessionNotActive,
    InvalidParameters,
    OrderNotActive,
    OrderBusy,
    TooManyPendingRequests,
    FloodPenaltyActive,
    UncertainOutcomeBlocksNewOrders,
    ClOrdIdExhausted,
    RateLimited,
    EncodeFailed,
    TransportFailed,
};

struct TwimeOrderSubmitResult {
    TwimeOrderSubmitStatus status{TwimeOrderSubmitStatus::SessionNotActive};
    std::uint64_t cl_ord_id{0};
    std::uint64_t sequence_number{0};
    std::uint64_t retry_after_ms{0};

    [[nodiscard]] bool sent() const noexcept {
        return status == TwimeOrderSubmitStatus::Sent;
    }
};

enum class TwimeOrderRequestKind {
    NewOrder,
    Cancel,
    Replace,
    MassCancel,
};

enum class TwimeOrderRequestState {
    PendingAck,
    Accepted,
    RejectedBusiness,
    RejectedSession,
    RejectedFlood,
    // The session ended before a response arrived. The exchange may or may not have applied the request.
    Uncertain,
    // An operator declared the request not applied after checking another source.
    ResolvedNotApplied,
};

struct TwimeOrderRequestRecord {
    std::uint64_t cl_ord_id{0};
    TwimeOrderRequestKind kind{TwimeOrderRequestKind::NewOrder};
    TwimeOrderRequestState state{TwimeOrderRequestState::PendingAck};
    std::uint64_t outbound_sequence_number{0};
    std::uint64_t sent_at_ms{0};
    std::int64_t target_order_id{0}; // Cancel / Replace
    std::int64_t result_order_id{0}; // NewOrder / Replace once accepted
    std::int64_t reject_code{0};
    std::int32_t total_affected_orders{0}; // MassCancel once accepted
    std::int32_t security_id{0};
    std::int64_t price_mantissa{0};
    std::uint32_t quantity{0};
};

enum class TwimeTrackedOrderState {
    Active,
    PartiallyFilled,
    Filled,
    Cancelled,
    Replaced,
};

struct TwimeTrackedOrder {
    std::int64_t order_id{0};
    std::uint64_t cl_ord_id{0}; // request that created this order id; zero if not sent by this instance
    std::int64_t prev_order_id{0};
    std::int32_t security_id{0};
    std::optional<TwimeOrderSide> side;
    std::int64_t price_mantissa{0};
    std::uint32_t order_qty{0};
    // Remaining quantity as last reported by the exchange (ExecutionSingleReport.OrderQty).
    std::uint32_t leaves_qty{0};
    std::uint64_t filled_qty{0};
    std::uint32_t cancelled_qty{0};
    TwimeTrackedOrderState state{TwimeTrackedOrderState::Active};
    // ClOrdID of the cancel or replace currently awaiting a response; zero if none.
    std::uint64_t busy_cl_ord_id{0};
    std::uint64_t last_inbound_sequence_number{0};
};

enum class TwimeOrderFlowEventType {
    RequestSent,
    RequestRejected,
    RequestUncertain,
    RequestResolvedNotApplied,
    OrderAccepted,
    OrderCancelled,
    OrderReplaced,
    OrderExecution,
    MassCancelAccepted,
    UnmatchedResponse,
    FloodPenaltyStarted,
};

struct TwimeOrderFlowEvent {
    TwimeOrderFlowEventType type{TwimeOrderFlowEventType::RequestSent};
    TwimeOrderRequestKind request_kind{TwimeOrderRequestKind::NewOrder};
    std::uint64_t cl_ord_id{0};
    std::int64_t order_id{0};
    std::int64_t prev_order_id{0};
    std::int64_t trade_id{0};
    std::int64_t reason_code{0};
    std::int64_t price_mantissa{0};
    std::uint32_t last_qty{0};
    std::uint32_t leaves_qty{0};
    std::int32_t total_affected_orders{0};
    std::uint16_t template_id{0};
    std::uint64_t sequence_number{0};
    bool retransmitted{false};
};

struct TwimeOrderFlowConfig {
    // First ClOrdID to allocate. The caller must supply a value above every ClOrdID already used by this login.
    std::uint64_t first_cl_ord_id{1};
    std::size_t max_pending_requests{256};
    bool block_new_orders_while_uncertain{true};
    std::string compliance_id{"Algorithm"};
};

struct TwimeOrderFlowCounters {
    std::uint64_t requests_sent{0};
    std::uint64_t requests_accepted{0};
    std::uint64_t requests_rejected{0};
    std::uint64_t executions{0};
    std::uint64_t unmatched_responses{0};
    std::uint64_t ignored_application_messages{0};
};

class TwimeOrderFlow final : public TwimeApplicationListener {
  public:
    // Registers itself as the session's application listener; unregisters on destruction.
    TwimeOrderFlow(TwimeOrderFlowConfig config, TwimeSession& session, TwimeSessionClock& clock);
    ~TwimeOrderFlow() override;

    TwimeOrderFlow(const TwimeOrderFlow&) = delete;
    TwimeOrderFlow& operator=(const TwimeOrderFlow&) = delete;

    TwimeOrderSubmitResult submit_new_order(const TwimeNewOrderParams& params);
    TwimeOrderSubmitResult submit_cancel(const TwimeCancelOrderParams& params);
    TwimeOrderSubmitResult submit_replace(const TwimeReplaceOrderParams& params);
    TwimeOrderSubmitResult submit_mass_cancel(const TwimeMassCancelParams& params);

    // Operator action: declare an Uncertain request as not applied by the exchange. Returns false unless the
    // request exists and is Uncertain.
    bool resolve_uncertain_as_not_applied(std::uint64_t cl_ord_id);

    [[nodiscard]] const TwimeOrderRequestRecord* find_request(std::uint64_t cl_ord_id) const;
    [[nodiscard]] const TwimeTrackedOrder* find_order(std::int64_t order_id) const;
    [[nodiscard]] std::size_t pending_request_count() const noexcept;
    [[nodiscard]] std::size_t uncertain_request_count() const noexcept;
    [[nodiscard]] std::uint64_t next_cl_ord_id() const noexcept;
    [[nodiscard]] std::uint64_t flood_penalty_until_ms() const noexcept;
    [[nodiscard]] const TwimeOrderFlowCounters& counters() const noexcept;
    [[nodiscard]] std::vector<TwimeOrderFlowEvent> drain_events();

    void on_twime_inbound_message(const moex::twime_sbe::DecodedTwimeMessage& message, std::uint64_t sequence_number,
                                  bool retransmitted) override;
    void on_twime_session_state_changed(TwimeSessionState state) override;

  private:
    [[nodiscard]] std::optional<TwimeOrderSubmitStatus> precheck(TwimeOrderRequestKind kind) const;
    TwimeOrderSubmitResult send(TwimeOrderRequestRecord record, const moex::twime_sbe::TwimeEncodeRequest& request);
    TwimeOrderRequestRecord* claim_request(std::uint64_t cl_ord_id, TwimeOrderRequestKind kind);
    void close_request(TwimeOrderRequestRecord& record, TwimeOrderRequestState state);
    void release_busy_order(const TwimeOrderRequestRecord& record);
    void reject_request(const moex::twime_sbe::DecodedTwimeMessage& message, TwimeOrderRequestState state,
                        std::int64_t reason_code, std::uint64_t sequence_number);

    TwimeOrderFlowConfig config_;
    TwimeSession& session_;
    TwimeSessionClock& clock_;
    std::uint64_t next_cl_ord_id_{1};
    std::uint64_t flood_penalty_until_ms_{0};
    std::size_t pending_requests_{0};
    std::size_t uncertain_requests_{0};
    std::unordered_map<std::uint64_t, TwimeOrderRequestRecord> requests_;
    std::unordered_map<std::int64_t, TwimeTrackedOrder> orders_;
    TwimeOrderFlowCounters counters_{};
    std::vector<TwimeOrderFlowEvent> events_;
};

} // namespace moex::twime_trade
