#pragma once

#include "moex/twime_trade/twime_session.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace moex::twime_trade {

class TwimeClOrdIdStore;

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
    // Keep the order's current quantity; the requested one is ignored.
    DontChangeOrderQty,
    // Replace with the requested price and quantity.
    ChangeOrderQty,
    // Replace if the order's quantity equals the requested one, otherwise cancel the order.
    CheckOrderQtyAndCancelOrder,
    // New quantity is the requested one less what has filled; cancel the order if that is zero or less.
    FixStyleReplace,
};

enum class TwimeMassCancelSide {
    AllOrders,
    Buy,
    Sell,
};

// SecurityTypeSet bits for TwimeMassCancelParams::security_type_mask.
inline constexpr std::uint8_t kTwimeSecurityTypeFuture = 0x01;
inline constexpr std::uint8_t kTwimeSecurityTypeOption = 0x02;
inline constexpr std::uint8_t kTwimeSecurityTypeMultileg = 0x04;

// ClientFlagsSet bits for the client_flags of a new order, cancel or replace.
// Do not check the limits (options): the exchange marks the order with the DontCheckLimits flag.
inline constexpr std::uint8_t kTwimeClientFlagDontCheckLimits = 0x01;
// The request is made on behalf of the National Clearing Centre; only a clearing member's login may send it.
inline constexpr std::uint8_t kTwimeClientFlagNccRequest = 0x02;

// An iceberg order shows only part of its quantity in the book.
struct TwimeIcebergParams {
    // The quantity shown at a time. Required, at least 1 and at most the order quantity.
    std::uint32_t display_qty{0};
    // The shown quantity varies by up to this much from one shown part to the next; zero: it does not vary.
    std::uint32_t display_variance_qty{0};
    // Send NewOrderIcebergX, which carries TimeInForce, instead of NewOrderIceberg (Day or GTD only).
    bool extended{false};
};

// Prices are Decimal5 mantissas (price * 100000). Accounts are the 7-character client code.
struct TwimeNewOrderParams {
    std::int32_t security_id{0};
    TwimeOrderSide side{TwimeOrderSide::Buy};
    std::int64_t price_mantissa{0};
    std::uint32_t quantity{0};
    TwimeOrderTimeInForce time_in_force{TwimeOrderTimeInForce::Day};
    std::uint64_t expire_date_ns{0}; // UTC nanoseconds since the Unix epoch; required for GTD, zero otherwise
    std::int32_t cl_ord_link_id{0};
    std::string account;
    std::uint8_t client_flags{0}; // kTwimeClientFlag* bits
    // Present: an iceberg order (NewOrderIceberg, or NewOrderIcebergX when extended).
    std::optional<TwimeIcebergParams> iceberg;
};

struct TwimeCancelOrderParams {
    std::int64_t order_id{0};
    std::int32_t security_id{0};
    std::string account;
    std::uint8_t client_flags{0}; // kTwimeClientFlag* bits
    // The order is an iceberg order: OrderIcebergCancelRequest is sent.
    bool iceberg{false};
};

struct TwimeReplaceOrderParams {
    std::int64_t order_id{0};
    std::int32_t security_id{0};
    std::int64_t price_mantissa{0};
    std::uint32_t quantity{0};
    TwimeOrderReplaceMode mode{TwimeOrderReplaceMode::DontChangeOrderQty};
    std::int32_t cl_ord_link_id{0};
    std::string account;
    std::uint8_t client_flags{0}; // kTwimeClientFlag* bits
    // The order is an iceberg order: OrderIcebergReplaceRequest is sent. It changes the price only, so quantity
    // and mode are not sent.
    bool iceberg{false};
};

struct TwimeMassCancelParams {
    // Absent: every instrument. Sent as the schema null value.
    std::optional<std::int32_t> security_id;
    // Absent or zero: no link filter. A non-zero value cancels exactly the orders with that ClOrdLinkID, and
    // the exchange then ignores Side, SecurityGroup and SecurityID.
    std::optional<std::int32_t> cl_ord_link_id;
    TwimeMassCancelSide side{TwimeMassCancelSide::AllOrders};
    // Required, non-zero: which instrument types to cancel (kTwimeSecurityType* bits).
    std::uint8_t security_type_mask{0};
    // A suffix of "%%%" means all client accounts.
    std::string account;
    // Empty or "%": every underlying.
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
    // The ClOrdID store could not make the next ClOrdID durable; nothing was sent.
    ClOrdIdNotReserved,
    RateLimited,
    EncodeFailed,
    // The session failed while sending; the exchange cannot have received the request. Nothing is kept.
    NotSentSessionFaulted,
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
    // The request was queued, but the session ended before a complete copy left; the exchange never got it.
    NotSent,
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
    TwimeOrderReplaceMode replace_mode{TwimeOrderReplaceMode::DontChangeOrderQty};
    // A Replace in mode 2 or 3 that the exchange carried out by cancelling the order.
    bool replace_cancelled_order{false};
};

enum class TwimeTrackedOrderState {
    Active,
    PartiallyFilled,
    Filled,
    Cancelled,
    Replaced,
    // The exchange removed the order at the main clearing (EmptyBook for the order's trading session).
    RemovedAtClearing,
};

struct TwimeTrackedOrder {
    std::int64_t order_id{0};
    std::uint64_t cl_ord_id{0}; // request that created this order id; zero if not sent by this instance
    std::int64_t prev_order_id{0};
    std::int32_t security_id{0};
    std::int32_t trading_session_id{0};
    std::optional<TwimeOrderSide> side;
    std::int64_t price_mantissa{0};
    std::uint32_t order_qty{0};
    // Remaining quantity as last reported by the exchange (ExecutionSingleReport.OrderQty).
    std::uint32_t leaves_qty{0};
    std::uint64_t filled_qty{0};
    // OrderQty of the OrderCancelResponse, as the exchange reported it.
    std::uint32_t cancelled_qty{0};
    TwimeTrackedOrderState state{TwimeTrackedOrderState::Active};
    // An order on a multileg instrument: its ExecutionSingleReports are technical leg trades.
    bool multileg{false};
    // An acceptance (or, for a replacement order, its replace confirmation) has been seen. A fill can create the
    // record earlier.
    bool acceptance_seen{false};
    // ClOrdID of the cancel or replace currently awaiting a response; zero if none.
    std::uint64_t busy_cl_ord_id{0};
    std::uint64_t last_inbound_sequence_number{0};
    // TrdMatchIDs already applied, so that a repeated report does not count a fill twice.
    std::vector<std::int64_t> trade_ids;
};

enum class TwimeOrderFlowEventType {
    RequestSent,
    RequestRejected,
    RequestUncertain,
    RequestResolvedNotApplied,
    RequestNotSent,
    OrderAccepted,
    OrderCancelled,
    OrderReplaced,
    OrderExecution,
    // A multi-day order came back for the next trading session under a new OrderID (prev_order_id is the old).
    OrderRelisted,
    OrderRemovedAtClearing,
    // A technical leg trade of a multileg order; the order's quantities are not changed by it.
    LegExecution,
    DuplicateExecutionIgnored,
    MassCancelAccepted,
    // A response whose ClOrdID this instance never sent, or an acceptance under a new OrderID that is not a
    // relisting for a later trading session.
    UnmatchedResponse,
    // A message about an order with a null ClOrdID: changed by someone else (broker, mass cancel by another
    // login, cancel on disconnect without an ID).
    UnsolicitedUpdate,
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
    std::int32_t trading_session_id{0};
    std::uint16_t template_id{0};
    std::uint64_t sequence_number{0};
    bool retransmitted{false};
};

struct TwimeOrderFlowConfig {
    // First ClOrdID to allocate. The caller must supply a value above every ClOrdID already used by this login.
    std::uint64_t first_cl_ord_id{1};
    std::size_t max_pending_requests{256};
    // Settled requests and finished orders kept for lookup. Once either map holds twice this many, the oldest
    // settled ones are dropped down to this many, so memory stays bounded over a long day. A repeated execution
    // report for an order dropped this way would no longer be recognised as a repeat; keep the value well above
    // the number of orders a session can still hear about.
    std::size_t max_retained_records{100000};
    bool block_new_orders_while_uncertain{true};
    std::string compliance_id{"Algorithm"};
    // Optional, not owned: when set, every ClOrdID is reserved in it before it is sent, so that no later process
    // repeats it. It must have started at or below first_cl_ord_id.
    TwimeClOrdIdStore* cl_ord_id_store{nullptr};
};

struct TwimeOrderFlowCounters {
    std::uint64_t requests_sent{0};
    std::uint64_t requests_accepted{0};
    std::uint64_t requests_rejected{0};
    std::uint64_t requests_not_sent{0};
    std::uint64_t executions{0};
    std::uint64_t leg_executions{0};
    std::uint64_t duplicate_executions_ignored{0};
    std::uint64_t unmatched_responses{0};
    std::uint64_t unsolicited_updates{0};
    // An acceptance or replace confirmation that changed nothing (seen before); not published again.
    std::uint64_t repeated_responses{0};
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
    // OrderMassCancelByBFLimitRequest: the clearing centre's check of the brokerage firm's collateral, which
    // cancels the firm's orders when it is not enough. Answered like a mass cancel (OrderMassCancelResponse).
    TwimeOrderSubmitResult submit_mass_cancel_by_bf_limit(std::string_view account);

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
    [[nodiscard]] std::size_t retained_request_count() const noexcept;
    [[nodiscard]] std::size_t retained_order_count() const noexcept;
    void on_twime_session_state_changed(TwimeSessionState state) override;
    void on_twime_application_messages_not_sent(std::span<const std::uint64_t> outbound_sequence_numbers) override;

  private:
    void handle_inbound(const moex::twime_sbe::DecodedTwimeMessage& message, std::uint64_t sequence_number,
                        bool retransmitted);
    void prune_if_needed();
    [[nodiscard]] std::optional<TwimeOrderSubmitStatus> precheck(TwimeOrderRequestKind kind) const;
    [[nodiscard]] bool target_busy_with_pending_request(std::int64_t order_id) const;
    TwimeOrderSubmitResult send(TwimeOrderRequestRecord record, const moex::twime_sbe::TwimeEncodeRequest& request);
    TwimeOrderRequestRecord* claim_request(std::uint64_t cl_ord_id, TwimeOrderRequestKind kind);
    void close_request(TwimeOrderRequestRecord& record, TwimeOrderRequestState state);
    void mark_busy(std::int64_t order_id, std::uint64_t cl_ord_id);
    void release_busy(const TwimeOrderRequestRecord& record);
    TwimeTrackedOrder& order_record(std::int64_t order_id, bool* inserted = nullptr);
    void reject_request(const moex::twime_sbe::DecodedTwimeMessage& message, TwimeOrderRequestState state,
                        std::int64_t reason_code, std::uint64_t sequence_number);
    void note_unmatched(const moex::twime_sbe::DecodedTwimeMessage& message, std::uint64_t cl_ord_id,
                        std::int64_t order_id, std::uint64_t sequence_number, bool retransmitted);

    TwimeOrderFlowConfig config_;
    TwimeSession& session_;
    TwimeSessionClock& clock_;
    std::uint64_t next_cl_ord_id_{1};
    std::uint64_t flood_penalty_until_ms_{0};
    std::size_t pending_requests_{0};
    std::size_t uncertain_requests_{0};
    // ClOrdID being submitted right now: its outcome comes from the send result, not from session callbacks.
    std::uint64_t submitting_cl_ord_id_{0};
    std::unordered_map<std::uint64_t, TwimeOrderRequestRecord> requests_;
    std::unordered_map<std::int64_t, TwimeTrackedOrder> orders_;
    // OrderID -> ClOrdID of the cancel or replace awaiting its outcome, also for orders not seen yet.
    std::unordered_map<std::int64_t, std::uint64_t> busy_targets_;
    // OrderID -> TrdMatchIDs of technical leg reports already published, also for orders not seen yet.
    std::unordered_map<std::int64_t, std::vector<std::int64_t>> leg_trade_ids_;
    TwimeOrderFlowCounters counters_{};
    std::vector<TwimeOrderFlowEvent> events_;
};

} // namespace moex::twime_trade
