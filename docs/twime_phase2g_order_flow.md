# Phase 2G: TWIME Offline Order Flow

Phase 2G adds the application-layer order flow on top of the Phase 2B session
FSM. It runs against the fake and loopback transports only.

## Scope

- `TwimeSession::send_application_message`: sends one client-to-server
  application message while the session is `Active`
- `TwimeApplicationListener`: in-order inbound messages and session state
  changes, delivered from inside the session's poll or command call
- `TwimeOrderFlow` (`twime_order_flow.hpp`): builds `NewOrderSingle`,
  `OrderCancelRequest`, `OrderReplaceRequest` and `OrderMassCancelRequest`,
  allocates `ClOrdID`, and tracks request and order state from
  `NewOrderSingleResponse`, `OrderCancelResponse`, `OrderReplaceResponse`,
  `OrderMassCancelResponse`, `ExecutionSingleReport`,
  `ExecutionMultilegReport`, `BusinessMessageReject`, `SessionReject` and
  `FloodReject`
- five synthetic cert scenarios under `cert/scenarios/twime/order_*.yaml`

## Non-goals

- any external send: nothing in this phase is wired to the live session
  runner, `ConnectorHost`, the C ABI, or AlorEngine
- iceberg orders, `OrderMassCancelByBFLimitRequest`
- durable order or `ClOrdID` persistence
- reconciliation against PLAZA II (the Phase 4A reconciler is unchanged)

## Fail-closed rules

- A locally refused request (wrong session state, invalid parameters, busy
  order, flood penalty, local rate limit, encode failure) sends nothing,
  consumes no `ClOrdID` and no outbound sequence number, and never faults the
  session.
- A request is `Uncertain` when the session reaches `Faulted`, `Terminated` or
  `Rejected` before its response arrived, or when the transport failed during
  the write. It is never reported as rejected.
- While any request is `Uncertain`, new orders and replaces are refused
  (`block_new_orders_while_uncertain`, default on). Cancels and mass cancels
  are always allowed, and a cancel may supersede an `Uncertain` replace.
- An `Uncertain` request is resolved only by its own late response (for
  example after retransmission) or by the operator call
  `resolve_uncertain_as_not_applied`.
- One in-flight cancel or replace per order; a second is refused as
  `OrderBusy`.
- `FloodReject` blocks every submit until `PenaltyRemain` has elapsed.
- `OrderMassCancelResponse` records the affected count only. Per-order state
  changes only on that order's own `OrderCancelResponse`.
- `max_pending_requests` limits new orders and replaces, not cancels.

## Assumptions to confirm against the TWIME specification

These were not verifiable offline and must be checked before any TEST-network
order exercise:

- `ExecutionSingleReport.OrderQty` is the remaining quantity after the trade.
  The order becomes `Filled` when it is zero.
- `OrderCancelResponse.OrderQty` is the cancelled quantity.
- An absent `OrderMassCancelRequest` filter is sent as the schema null value.
- `EmptyBook` and `SystemEvent` are counted and otherwise ignored. If
  `EmptyBook` means the exchange dropped every order, tracked orders stay
  `Active` here until reconciled; cancels for them would be rejected.

## Known limits

- `ClOrdID` allocation is monotonic from `first_cl_ord_id` and is not
  persisted. The caller must supply a start value above every `ClOrdID` the
  login has already used.
- Request and order records are kept for the life of the object.
- The local rate-limit model refuses an application message instead of
  faulting; session-level messages keep the previous behaviour.

## Tests

```bash
ctest --test-dir build -R 'twime_order_flow|twime_cert_scenario_runner_test' --output-on-failure
build/apps/moex_twime_cert_runner --scenario-id twime_order_replace --output-dir build/twime-order
```

## Hardening done alongside this phase

- `TCP_NODELAY` is set on the TWIME socket.
- `Connect` is accepted from `Faulted`, closes a transport left open, and
  drops queued outbound bytes and partial inbound frames, so the live runner's
  scheduled reconnect now actually reconnects.
- `max_pending_outbound_bytes` (default 64 KiB) faults the session when the
  peer stops reading, instead of queueing without bound.
- The file persistence store writes through a temporary file and rename, skips
  unchanged snapshots, serves `load` from memory, and loads an unreadable
  snapshot as a dirty shutdown. It does not `fsync`: it is safe against a
  process crash, not a power loss.
- Recovery state is persisted only for sequenced sends.
- `cert_log_enabled` (default on) turns off per-message text formatting and the
  decode-back of outbound bytes; `max_cert_log_lines` bounds the log.
- The encoder refuses integers that do not fit the wire type and strings longer
  than the field.

## Recovery

- A reconnect requests every message the exchange sent while the login was
  away, after a clean shutdown as well as a dirty one. A first-ever start (no
  snapshot) still begins at the acknowledged `NextSeqNo`.
- A missed range is requested in rounds of at most the per-request limit (10,
  or 1000 in full-recovery mode) until it is complete. A range above
  `max_recovery_backlog_messages` (default 10000) faults instead.
- On a byte stream, exactly the `Count` messages after a `Retransmission` are
  numbered from the requested range. Live messages that arrive during recovery
  are held back (up to `max_deferred_live_messages`) and processed after the
  backlog, so delivery and the persisted cursor stay in exchange order.
- Heartbeats continue while `Recovering`.

Assumption to confirm against the specification: retransmitted messages follow
their `Retransmission` message contiguously, with no live message inside the
batch.

## Liveness and clock

- An established session (`Active` or `Recovering`) faults when no inbound
  message of any kind has arrived for `inbound_silence_timeout_intervals`
  keepalive intervals (default 3; zero disables). Requests in flight become
  `Uncertain`. This assumes the exchange sends a `Sequence` heartbeat every
  interval when it has nothing else to send; confirm against the specification.
- The live runner moves the session clock forward to wall-clock time at start
  (`align_session_clock_to_wall_time`, default on), so `Establish` and
  `RetransmitRequest` timestamps are nanoseconds since the Unix epoch. The
  clock then advances monotonically from the steady clock.

## Simplification

- One private constructor behind the two public ones; one `send_establish`.
- One `fault(event)` helper: every fault records the pre-fault state in its
  event and then changes state, in that order. Encode and decode failures now
  emit a `Faulted` event as well.
- Template ids come from the generated `TwimeTemplateId` enum in the session,
  order flow, rate-limit model, live runner, scenario runner and reconciler.
- `TwimeSessionCommandType::Connect` and `TwimeSessionState::Connecting`
  replace `ConnectFake` and `ConnectingFake`; the state is reported as
  `Connecting` in runner logs and summaries.
- Sample field values live once in `twime_sample_messages.hpp` and are shared
  by the scenario runner and the tests.

## One transport path

- `TwimeSession` takes only an `ITwimeByteTransport`. `TwimeFakeTransport` is
  now an in-memory byte transport scripted one whole message at a time, so the
  tests and synthetic scenarios drive the same code as the TCP transport.
- Frames no longer carry a sequence number or a `consumes_sequence` flag: as on
  the wire, the session numbers inbound application messages itself. The
  conditions that only explicit numbers could produce (a missing number, an
  application message ahead of its sequence, a retransmitted message that does
  not match its window) are gone with them.
- `TwimeCertScenarioAction` lost its `sequence_number` and `consumes_sequence`
  fields for the same reason.

## Clock and read path

- `TwimeSessionClock` (own header) replaces `TwimeFakeClock`. It is the
  session's only time base on every path: the live runner sets it to wall-clock
  time at start and advances it from a monotonic source; tests advance it by
  hand. The session never reads the system clock itself.
- The TCP transport reads with one `recv` per call instead of `poll`, `recv`
  and `ioctl(FIONREAD)`. After a read that did not fill the request it answers
  the caller's next call with would-block without a system call, so an inbound
  message costs one system call instead of four. Data or a close that arrives
  in that instant is seen on the following poll.

- The encoder also refuses an enum value given as a number that is not one of
  the schema's values; before, a signed value was truncated to the one-byte
  wire type (257 became `Buy`).

## Deliberately deferred

These review items were not done because they need a design change, and none
affects correctness:

- The codec finds messages and fields by name with linear scans and builds a
  field vector per message. Removing that needs generated typed encoders and
  decoders.
- The frame assembler allocates one vector per inbound frame, and the inbound
  journal keeps its own copy of the bytes.
- The recovery snapshot is still written once per sequenced message (with an
  atomic rename, without `fsync`). Removing that needs an append-only journal.
