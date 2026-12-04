# Phase 2G: TWIME Offline Order Flow

Phase 2G adds the application-layer order flow on top of the Phase 2B session
FSM, and hardens the session underneath it. It runs against the in-memory and
loopback transports only.

Section numbers below refer to the TWIME specification of 3 April 2026
(`spec-lock/prod/twime/cache/spectra_twime_en.pdf`) and the TWIME FAQ 1.0.1.

## Scope

- `TwimeSession::send_application_message`: sends one client-to-server
  application message while the session is `Active`
- `TwimeApplicationListener`: in-order inbound messages, session state changes,
  and application messages that never left (see "Fail-closed rules"),
  delivered from inside the session's poll or command call
- `TwimeOrderFlow` (`twime_order_flow.hpp`): builds `NewOrderSingle`,
  `OrderCancelRequest`, `OrderReplaceRequest` and `OrderMassCancelRequest`,
  allocates `ClOrdID`, and tracks request and order state from
  `NewOrderSingleResponse`, `OrderCancelResponse`, `OrderReplaceResponse`,
  `OrderMassCancelResponse`, `ExecutionSingleReport`,
  `ExecutionMultilegReport`, `EmptyBook`, `BusinessMessageReject`,
  `SessionReject` and `FloodReject`
- five synthetic cert scenarios under `cert/scenarios/twime/order_*.yaml`

## Non-goals

- any external send: nothing in this phase is wired to the live session
  runner, `ConnectorHost`, the C ABI, or AlorEngine
- iceberg orders, `OrderMassCancelByBFLimitRequest`
- the full recovery service connection (section 3.2.6); `FullRecoveryService`
  only raises the per-request limit
- durable order or `ClOrdID` persistence
- reconciliation against PLAZA II (the Phase 4A reconciler is unchanged)

## Fail-closed rules

- A locally refused request (wrong session state, invalid parameters, busy
  order, flood penalty, local rate limit, encode failure) sends nothing,
  consumes no `ClOrdID` and no outbound sequence number, and never faults the
  session.
- Requests are checked before anything is sent: a 7-character account on every
  request type; a quantity that is neither zero nor the UInt32 null value; a
  price mantissa within ±9999999999999999 (section 2.1.2); a security id that
  is neither zero nor null; a valid enum value for side, time in force, replace
  mode and mass-cancel side. An out-of-range enum value is refused, never
  replaced by a default.
- When the session ends (`Faulted`, `Rejected`, `Terminated`), it writes
  nothing more. Queued application messages are dropped, never written later,
  and reported through `on_twime_application_messages_not_sent`; their requests
  become `NotSent`. A message is dequeued only once its last byte is written,
  so every queued message is incomplete on the wire, and the connection is
  closed.
- A request whose message did leave becomes `Uncertain` when the session ends
  before its response. It is never reported as rejected.
- While any request is `Uncertain`, new orders and replaces are refused
  (`block_new_orders_while_uncertain`, default on). Cancels and mass cancels
  are always allowed, and a cancel may supersede an `Uncertain` replace.
- An `Uncertain` request is resolved only by its own late response (for
  example after retransmission) or by the operator call
  `resolve_uncertain_as_not_applied`.
- One in-flight cancel or replace per order, also for an `OrderID` this
  instance has not seen yet; a second is refused as `OrderBusy`.
- `FloodReject.PenaltyRemain` is in microseconds (section 3.1.8); every submit
  is refused until it has elapsed, rounded up to the next millisecond.

## Order state

- A replace in mode 2 or 3 may be carried out as a cancel; the request is then
  `Accepted` with `replace_cancelled_order` set (section 4.1.6, figure 29).
- `EmptyBook` removes every open order of its `TradingSessionID`
  (`RemovedAtClearing`, section 4.2.6). A multi-day order that comes back for
  the next trading session under its `ClOrdID` and a new `OrderID` is reported
  as `OrderRelisted` (section 4.2.8).
- `OrderMassCancelRequest` sends `ClOrdLinkID` 0 when no link filter is wanted;
  a non-zero value overrides side, group and security (section 4.1.8). The
  instrument types (`SecurityType`) must be given explicitly.
- `OrderMassCancelResponse` records the affected count only. Each order changes
  on its own `OrderCancelResponse`, which the exchange sends first (section
  4.2.3.1).
- A fill with a `TrdMatchID` already applied is ignored. An execution that
  arrives before the acceptance creates the order, and the acceptance fills in
  what was missing without undoing the fill. For a multileg order only the
  `ExecutionMultilegReport` changes quantities; the technical leg reports
  (`Flags` bit 27, section 4.2.5.4) are counted and published separately.
- A message with a null `ClOrdID` is an unsolicited change by someone else
  (broker, mass cancel by another login) and is counted as such, not as an
  unmatched response.

## Recovery

- Every server application message takes one inbound sequence number; session
  messages take none (section 3.2.3). The wire carries no number on each
  message, so the session counts.
- `Retransmission.NextSeqNo` is the number of the first retransmitted message,
  and `RequestTimestamp` echoes the request's `Timestamp` (section 3.1.6). A
  reply that does not match the outstanding request faults the session. Only
  one request is outstanding at a time; an operator request while another runs
  is refused.
- A missed range is requested in rounds of at most the per-request limit (10,
  or 1000 in full-recovery mode) until it is complete. A range above
  `max_recovery_backlog_messages` (default 10000) faults instead.
- Exactly the `Count` messages after a `Retransmission` belong to the
  requested range; the exchange holds new messages until the request is done
  (section 3.2.4). Live messages that arrive before processing starts are held
  back and handled after the backlog, in exchange order.
- Each numbered message is handed to the listener before its position is
  saved, and a batch's last message before the next batch is requested, so a
  failure in between makes the next session ask for the message again instead
  of skipping it.
- A reconnect with a saved position requests every message the exchange sent
  while the login was away, after a clean shutdown as well as a dirty one. A
  first-ever start begins at the acknowledged `NextSeqNo`.
- The nightly counter reset (section 3.2.7):
  - `Terminate(SequenceReset)` ends the session cleanly and is saved; the next
    session starts counting at the new `NextSeqNo` without asking for
    anything.
  - A `NextSeqNo` at or below the saved position starts counting there.
  - A `NextSeqNo` above the saved position after a 01:00–05:00 Moscow-time
    window has passed since the last session (or with the last activity
    unknown) faults with `MessageCounterResetAmbiguous`: the missing range
    cannot be identified, so it has to be reconciled elsewhere.
    `detect_counter_reset_window` switches this off for clocks not on
    wall-clock time.

## Persistence

- The recovery state is saved after every numbered message, with the session
  clock time of the save (`last_activity_ms`).
- A save that fails faults the session (`RecoveryStateUnusable`).
- The file store parses whole tokens only. A file with a missing, unknown or
  repeated key, or a value that is not a whole number or 0/1, loads as
  untrusted. The session then refuses to connect, and no store overwrites the
  file: a person has to reconcile and remove it. Files written before
  `counter_reset_pending` and `last_activity_ms` existed stay readable, with the
  last activity unknown.
- One store per folder: the first save takes an exclusive lock, and a second
  writer's saves fail.
- Writes go through a temporary file and a rename; a failed write or rename is
  reported and the temporary file removed. There is no `fsync`, so a crash of
  the process cannot leave a truncated file but a power loss can.

## Liveness and clock

- The client sends a heartbeat at its own interval, the one it promised in
  `Establish`; the exchange's interval from `EstablishmentAck` can differ
  (section 3.2.2, FAQ 4.4) and only governs what the exchange sends.
- An established session (`Active` or `Recovering`) faults when nothing has
  arrived for `inbound_silence_timeout_intervals` of the exchange's intervals
  (default 3; zero disables). The exchange sends at least one message per
  interval (section 3.2.2).
- `TwimeSessionClock` is the session's only time base. The live runner sets it
  to wall-clock time at start (`align_session_clock_to_wall_time`, default on),
  so `Establish` and `RetransmitRequest` timestamps are nanoseconds since the
  Unix epoch, and the counter-reset check works; it then advances from a
  monotonic source.
- The login is redacted from every certification line, event and journal text
  the session produces; only the wire message carries it.

## Transport

- `TwimeSession` takes only an `ITwimeByteTransport`. `TwimeFakeTransport` is
  an in-memory byte transport scripted one whole message at a time, so the
  tests and synthetic scenarios drive the same code as the TCP transport.
- `TCP_NODELAY` is set on the TWIME socket.
- The TCP transport reads with one `recv` per call. After a read that did not
  fill the request it answers the next call with would-block without a system
  call; data or a close that arrives in that instant is seen on the following
  poll.
- `max_pending_outbound_bytes` (default 64 KiB) faults the session when the
  peer stops reading. The written prefix of the queue is dropped before new
  bytes are added, so partial writes cannot grow it.
- `Connect` is accepted from `Faulted`; it closes a transport left open and
  drops queued bytes and partial inbound frames.

## Codec

- The encoder refuses integers that do not fit the wire type, strings longer
  than the field, and enum values (by name or number) that are not in the
  schema.
- Every enum and set name in the schema fits the field value type (the longest
  has 27 characters).

## Assumptions still to confirm on the TEST system

- `RequestTimestamp` in `Retransmission` is exactly the request's
  `Timestamp`. A mismatch faults the session, so a wrong assumption shows up as
  a failed recovery, never as a skipped message.
- The technical leg reports of a multileg fill carry `Flags` bit 27, or follow
  the `ExecutionMultilegReport` for the same order.
- `OrderCancelResponse.OrderQty` is recorded as reported; whether it is exactly
  the unfilled balance just cancelled is not stated in the field table.
- `SecurityType` 0 in a mass cancel is not given a meaning by the
  specification, so it is refused locally.

## Review of 4 December 2026

Codex reviewed commit e148262f and reported 21 findings. Twenty are fixed as
described above. Finding 7 (a heartbeat announcing a higher `NextSeqNo` during
recovery is not kept) is not changed: section 3.2.4 says the exchange holds new
messages while a retransmission request is processed and sends them, in order,
right after it. Messages announced by such a heartbeat therefore arrive next,
live, and are numbered in turn; outside recovery the heartbeat check still
applies.

## Deliberately deferred

These were not done because they need a design change, and none affects
correctness:

- The codec finds messages and fields by name with linear scans and builds a
  field vector per message. Removing that needs generated typed encoders and
  decoders.
- The frame assembler allocates one vector per inbound frame, and the inbound
  journal keeps its own copy of the bytes.
- The recovery snapshot is written once per numbered message. Removing that
  needs an append-only journal.

## Known limits

- `ClOrdID` allocation is monotonic from `first_cl_ord_id` and is not
  persisted. The caller must supply a start value above every `ClOrdID` the
  login has used in the trading session, and for the lifetime of any
  multi-day order (section 4.2.10).
- Request and order records are kept for the life of the object, and are lost
  when the process ends.
- The local rate-limit model refuses an application message instead of
  faulting; session-level messages keep the previous behaviour.

## Tests

```bash
PATH="$PWD/build/.venv/bin:$PATH" ctest --test-dir build -L twime --output-on-failure
build/apps/moex_twime_cert_runner --scenario-id twime_order_replace --output-dir build/twime-order
```

`twime_review_session_test` and `twime_order_flow_review_test` hold one case
per review finding.
