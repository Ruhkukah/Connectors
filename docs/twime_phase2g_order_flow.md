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

- any external send other than the one-order live check below: nothing else
  in this phase is wired to the live session runner, `ConnectorHost`, the C
  ABI, or AlorEngine
- iceberg orders, `OrderMassCancelByBFLimitRequest`
- the full recovery service connection (section 3.2.6); `FullRecoveryService`
  only raises the per-request limit
- durable order persistence (`ClOrdID` persistence is `TwimeClOrdIdStore`)
- reconciliation against PLAZA II (the Phase 4A reconciler is unchanged)

## Fail-closed rules

- A locally refused request (wrong session state, invalid parameters, busy
  order, flood penalty, local rate limit, encode failure) sends nothing,
  consumes no `ClOrdID` and no outbound sequence number, and never faults the
  session.
- Requests are checked before anything is sent: a 7-character account of
  letters and digits on every request type (a mass cancel may end it in `%%%`
  for every client of the firm, section 4.1.8); a quantity that is neither zero nor the UInt32 null value; a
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
- A request whose own write fails before its last byte is out is reported as
  `NotSentSessionFaulted` and leaves no `ClOrdID`, pending request or
  uncertainty behind.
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
  a later trading session under its `ClOrdID` and an `OrderID` not seen before
  is reported as `OrderRelisted` (section 4.2.8). A new `OrderID` for the same
  `ClOrdID` that is not for a later trading session is reported as unmatched
  and changes nothing.
- An acceptance or replace confirmation never undoes what has happened since:
  fills stay, and so does the remaining quantity from the latest fill. One
  seen before for the same `OrderID` is a repeat, and nothing is published
  again (`repeated_responses`). The first one for an order that a fill created
  is not a repeat: it is published, and links a relisting or a replacement.
- Technical leg reports are de-duplicated by their own trade id, also for an
  order not seen yet, and never change the order's quantities.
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
  reply that does not match the outstanding request faults the session, and
  so does a second `Retransmission` for the same request. Only one request is
  outstanding at a time; an operator request while another runs is refused.
- A missed range is requested in rounds of at most the per-request limit (10,
  or 1000 in full-recovery mode) until it is complete. A range above
  `max_recovery_backlog_messages` (default 10000) faults instead.
- With `auto_request_retransmit_on_gap` off, a gap is still recorded: the
  session stays `Recovering`, orders wait, and later live messages are held
  back. An operator asks for the range; a request must start at the next
  missing message and stay within the missing range, otherwise it is refused.
  The range is recorded before `Recovering` is announced, so this holds for a
  listener that asks from inside that announcement too.
- A recovery that makes no progress (no request answered, no missing message
  received) for `recovery_progress_timeout_ms` (default 30 s; zero disables)
  faults with `RecoveryStalled`, even while heartbeats keep arriving. The event
  gives what is still outstanding: the missing messages, or the rest of an
  operator's re-request of messages already processed. The next session asks
  again from the saved position.
- Nothing is numbered before `EstablishmentAck`. An application message before
  it faults the session without being handed on or saved, so the saved
  position and its confirmation time stay as they were, and an operator
  request is refused. Only an `Active` session compares a heartbeat's
  `NextSeqNo` with its position: not before the acknowledgement, not during a
  recovery, and not after the client's `Terminate`.
- Exactly the `Count` messages after a `Retransmission` belong to the
  requested range; the exchange holds new messages until the request is done
  (section 3.2.4). Live messages that arrive before processing starts are held
  back and handled after the backlog, in exchange order.
- Each numbered message is handed to the listener before its position is
  saved, and a batch's last message before the next batch is requested, so a
  failure in between makes the next session ask for the message again instead
  of skipping it.
- The session returns to `Active` only after the live messages held back during
  recovery have been handed on, so a listener that starts sending on `Active`
  is not ahead of them.
- A reconnect with a saved position requests every message the exchange sent
  while the login was away, after a clean shutdown as well as a dirty one. A
  first-ever start begins at the acknowledged `NextSeqNo`.
- The nightly counter reset (section 3.2.7):
  - `Terminate(SequenceReset)` ends the session cleanly and is saved; the next
    session starts counting at the new `NextSeqNo` without asking for
    anything.
  - A `NextSeqNo` at or below the saved position starts counting there.
  - A `NextSeqNo` above the saved position after a 01:00–05:00 Moscow-time
    window has passed since the exchange last confirmed the position (or with
    that time unknown) faults with `MessageCounterResetAmbiguous`: the missing
    range cannot be identified, so it has to be reconciled elsewhere.
    `detect_counter_reset_window` switches this off for clocks not on
    wall-clock time.
  - That stop is saved (`reconciliation_required`). Every later attempt, in
    this process or a new one, stops before connecting, until a person has
    reconciled the orders and removed or replaced the saved state.
  - The confirmation time (`last_activity_ms`) moves only on something the
    exchange sent: an accepted `EstablishmentAck`, a numbered message processed,
    or its `Terminate`. Connection attempts and the client's own orders do not
    move it, so neither a retry nor an order sent across the reset boundary
    can make an old gap look recent.

## Persistence

- The recovery state is saved after every numbered message.
- A save that fails faults the session (`RecoveryStateUnusable`).
- A position of zero or of the UInt64 null value (section 2.1.1) is never
  saved, loads as untrusted, and stops the connect.
- Only the session writes positions. The live runner adds its health figures
  to the snapshot the session saved, and writes nothing (and takes no lock)
  until its own session has saved in this process.
- The session's saves go through `TwimePersistentRecoveryStateStore`, which
  refuses to write when the saved recovery state is no longer the one it last
  loaded or saved: a session cannot undo a position or a stop that another
  writer saved after the session read the file. The session then faults with
  `RecoveryStateUnusable` and sends nothing.
- `TwimeSessionConfig::session_id` is also the key the state is saved under;
  its default stays `twime_fake_session` so saved state is found after an
  upgrade.
- The file store parses whole tokens only. A file with a missing, unknown or
  repeated key, or a value that is not a whole number or 0/1, loads as
  untrusted. The session then refuses to connect, and no store overwrites the
  file: a person has to reconcile and remove it. Files written before
  `counter_reset_pending` and `last_activity_ms` existed stay readable, with the
  last activity unknown.
- One store per folder: the first save takes an exclusive lock and keeps it.
  While another store holds it, saves fail; a later save tries again. Only the
  writer serves loads from memory; any other store reads the file each time.
- A save is refused when the caller's last load of that session saw something
  other than what is on disk now, so a store that read an older position
  cannot write it back over a newer one. It has to load again.
- A file a person has moved away after it was found unreadable no longer blocks
  saves.
- Writes go through a temporary file and a rename; a failed write or rename is
  reported and the temporary file removed. There is no `fsync`, so a crash of
  the process cannot leave a truncated file but a power loss can.
- The writer keeps using what it has in memory: a file edited or removed while
  a writer runs is not noticed, and the writer's next save replaces it. Change
  saved state only with every writer for the folder stopped, and never remove
  the `.writer.lock` file to force a handoff.

## Clearing a reconciliation stop

Two stops are saved, and every later connect, in this process or a new one,
stops before connecting until a person acts:

- `MessageCounterResetAmbiguous`: messages were missing across a possible
  counter reset, and `reconciliation_required` is saved.
- `RecoveryStateUnusable` at connect: the saved state cannot be read, or holds
  an impossible position.

`RecoveryStateUnusable` from a failed save is different. A disk error, or
another store holding the writer lock or having moved the state on, leaves the
saved state as it was; the automatic reconnect tries again and succeeds once
the cause is gone. The event's summary tells the two apart.

To clear a saved stop:

1. Stop the runner, its automatic reconnect, and every other writer of the
   state folder.
2. Keep a copy of the state file and the session's logs.
3. Reconcile the login's orders, trades, positions and outstanding requests
   for the affected period against an independent source (for example
   PLAZA II), and note the last confirmed message and why the next position
   was chosen.
4. Either install a replacement state file that was checked offline, or remove
   the file. Removing it makes the next session start at whatever number the
   exchange acknowledges, skipping any messages before it; do that only as a
   deliberate fresh start after step 3.
5. Before starting the runner, read the result back from a separate process
   that only loads (a new `TwimeFileSessionPersistenceStore` on the folder;
   loading takes no lock). Check that it holds the intended position, no stop,
   and is not untrusted, or that nothing is found after a removal. Only then
   start the runner.

An offline tool that does steps 2 and 4 under the writer lock is not part of
this change.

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

## Live order check

`TwimeLiveOrderCheck` (`twime_live_order_check.hpp`) and
`TwimeLiveOrderScript` (`twime_live_order_script.hpp`) are the only paths from
the order flow to a live session. The check places one day order for one lot
on a TEST session, cancels it once the exchange accepts it, and ends the
session. The script sends a short list of requests on one instrument and one
account (new, cancel, replace, mass cancel), one at a time, each with the
result the operator expects; it stops at the first surprise or unanswered
request, never repeats one, and cancels whatever of its own still rests before
it ends the session. `TwimeLiveSessionRunner::order_entry_session` hands out
the session only when
`TwimeManualOperatorGate::validate_test_order_send` passes:

- the environment is TEST and nothing is armed for production
- an external endpoint has the network and session arms
- `test_order_send_armed` is set, which a loopback endpoint needs as well

The operator runbook has the commands, the script format and the outcomes.

What the TEST system showed on 4 December 2026 (T+1, futures):

- A price outside the day's limits is refused with `BusinessMessageReject`,
  `OrdRejReason` 32, and an account outside the firm with 4170.
- A replace answers with a new `OrderID` and the old one as `PrevOrderID`; a
  cancel must then name the new `OrderID`.
- A mass cancel answers each cancelled order with an `OrderCancelResponse`
  that carries that order's own `ClOrdID` and the `MassCancel` flag, then one
  `OrderMassCancelResponse` with the count.
- A trade answers `NewOrderSingleResponse` and then `ExecutionSingleReport`
  with the same timestamp.
- An IOC that finds nothing to trade against answers `NewOrderSingleResponse`
  and then, with the same timestamp, an `OrderCancelResponse` that carries the
  order's own `ClOrdID`, the `IOC` flag and the whole quantity.
- An order that would trade against a resting order of the same account is
  refused with `BusinessMessageReject`, `OrdRejReason` 31; the resting order
  is untouched. A partial fill cannot be produced with one account alone.
- A GTD order is accepted with its `ExpireDate` echoed and the `Day` flag.
- A dropped connection (no `Terminate`) leaves the login's orders resting: an
  order was still there 15 s later and was cancelled by `OrderID` from a new
  connection. The new `EstablishmentAck` gave the next number the saved state
  expected, so nothing needed retransmission.
- 30 place-and-cancel pairs sent one after another (about 60 requests a second)
  were all answered, median 15 ms, slowest 45 ms; flood control did not start.
- A calendar spread order (one sell, then a cancel) is answered like an outright
  one, with the `MultiLeg` flag on the acceptance and the cancel, and an
  `OrderID` from a different number range. An option order behaves like a
  futures order.
- An order on an option series that the FAST definitions show in trading
  status 122 (the open ones show 17) is refused with `BusinessMessageReject`,
  `OrdRejReason` 3.

## Assumptions still to confirm on the TEST system

- The technical leg reports of a multileg fill carry `Flags` bit 27, or follow
  the `ExecutionMultilegReport` for the same order.
- `OrderCancelResponse.OrderQty` is recorded as reported; whether it is exactly
  the unfilled balance just cancelled is not stated in the field table.
- `SecurityType` 0 in a mass cancel is not given a meaning by the
  specification, so it is refused locally.
- Client codes are assumed to be letters and digits only; neither the
  specifications nor the FAQ and connection guide give the full alphabet.
  Check the assigned TEST account passes before using it.

The exact echo of `RequestTimestamp` is settled by the specification: the
Russian text of section 3.1.6 defines it as the sending time taken from the
`RetransmitRequest` message.

## Reviews of 4 December 2026

Codex reviewed commit e148262f and reported 21 findings. Twenty were fixed in
a49ec815. Finding 7 (a heartbeat announcing a higher `NextSeqNo` during
recovery is not kept) was not changed: section 3.2.4 says the exchange holds
new messages while a retransmission request is processed and sends them, in
order, right after it. Codex's re-review agreed and withdrew it.

The re-review of a49ec815 reported ten more problems, all fixed and covered by
`twime_review_session_test` and `twime_order_flow_review_test`:

- a retry or restart could ask for a range after the overnight stop;
- a write failure inside a send was reported as sent;
- the live runner could overwrite a saved position before start;
- a store that had read an older position could write it back;
- a changed default session id lost saved state;
- a repeated replace confirmation restored filled quantity;
- a replayed acceptance could retire a relisted order;
- the UInt64 null value was accepted as a position;
- seven padding bytes passed as an account;
- a store could not save again after its damaged file was removed.

The third review, of 4ea39bfd, reported seven more, all fixed with cases in
the same two test files:

- a session could write back a position another writer had moved on from,
  clearing its stop, during a normal `Connect`;
- with automatic requests off, a gap returned the session to `Active` at once;
- a fill before a relisted order's acceptance stopped the link;
- an order sent across the reset boundary moved the confirmation time;
- heartbeats could keep a stalled recovery waiting forever;
- a runner that never started could write health figures and take the lock;
- a repeated leg report for an order not seen yet was published twice.

The fourth review, of 97712db7, reported five more, all fixed with cases in
the same two test files:

- a listener that asked for messages when told of `Recovering` was not held to
  the missing range, so a message could be handed on twice and the position
  move past it;
- a repeated `Retransmission` kept a stalled recovery waiting;
- an application message before `EstablishmentAck` was numbered and saved,
  which could make an old gap look recent; a heartbeat before it could start a
  recovery;
- the first confirmation of a replacement made by someone else was counted as
  a repeat when a fill had come first;
- a stalled re-request of processed messages reported an impossible range.

It also corrected the procedure for clearing a stop. Two loopback tests polled
in tight bursts and failed under parallel load (the terminate flow in about a
third of runs, twelve at a time, before this change as well); they now wait by
time.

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

- `ClOrdID` allocation is monotonic from `first_cl_ord_id`. It is durable
  only when the caller sets `cl_ord_id_store`: every id is then reserved on
  disk, a block of 1000 per write, before it is sent, and an id that cannot be
  reserved is not sent (`ClOrdIdNotReserved`). The cert runner always uses it.
- Settled requests and finished orders are kept up to `max_retained_records`
  each; at twice that, the oldest are dropped. Requests awaiting an answer and
  open or busy orders are never dropped. A repeated execution report for a
  dropped order would no longer be recognised as a repeat.
- The certification log is kept in memory up to `max_cert_log_lines` (oldest
  half dropped at twice that) unless `cert_log_sink` sends each line elsewhere.
- Records are lost when the process ends.
- An open order whose trading session is unknown is not removed by `EmptyBook`.
  Every order response carries `TradingSessionID`, so this needs a response
  without one.
- The local rate-limit model refuses an application message instead of
  faulting; session-level messages keep the previous behaviour.

## Tests

```bash
PATH="$PWD/build/.venv/bin:$PATH" ctest --test-dir build -L twime --output-on-failure
build/apps/moex_twime_cert_runner --scenario-id twime_order_replace --output-dir build/twime-order
```

`twime_review_session_test` and `twime_order_flow_review_test` hold one case
per review finding.

`twime_live_order_check_test` runs the live order check over TCP against a
local fake exchange. It covers acceptance and cancel, a rejected order, an
unanswered order, a complete fill, a lost connection, and the refusals (no
arm, more than one lot, not a day order, no `ClOrdID`). `twime_live_order_script_test` does the same for order scripts: parsing and
its refusals, replace, mass cancel, an IOC round trip that ends flat, an
expected rejection, an unexpected acceptance that stops the script and is
cancelled by the clean-up, and an unanswered request that is not repeated. The
`twime_cert_runner_order_*` tests check the runner's arms and order fields
with `--validate-only`.
