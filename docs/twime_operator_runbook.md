# TWIME Operator Runbook

Phase 2F is still test-only.

## Safe defaults

- localhost is allowed without arming
- external TEST endpoints require `--armed-test-network`
- starting a real external session requires `--armed-test-session`
- sending an order requires `--armed-test-order-send` on top of the session
  arms, on localhost as well, and only the live order check below sends one
- credentials must come from local env/file sources

## External test-session bring-up

Use a local untracked profile override and a local credential source. Example:

```bash
build/apps/moex_cert_runner \
  --profile /local/untracked/test_twime_tcp_external.local.yaml \
  --armed-test-network \
  --armed-test-session \
  --credentials-env MOEX_TWIME_TEST_CREDENTIALS \
  --scenario cert/scenarios/twime/live_test_session_establish.yaml \
  --output-dir build/twime-live-test
```

## Live order check on TEST

Scenario `twime_live_test_order_place_cancel` sends one order on a TEST
session and cancels it. It needs every session arm, its own
`--armed-test-order-send`, and each order field stated:

```bash
build/apps/moex_twime_cert_runner \
  --profile-id twime_test_t0 \
  --endpoint-host <TEST gateway address> --endpoint-port <TWIME port> \
  --external-test-endpoint-enabled true \
  --armed-test-network --armed-test-session --armed-test-order-send \
  --credentials-source file --credentials-file <local login file> \
  --scenario-id twime_live_test_order_place_cancel \
  --order-security-id <SecurityID> --order-side buy --order-price <price> \
  --order-account <7-character client code> \
  --cl-ord-id-file <ClOrdID mark file for this login> \
  --output-dir <run folder>
```

Add `--validate-only` to check the arms and the order without connecting.

The check:

1. establishes the session and waits until it is `Active`
2. sends one `NewOrderSingle` for one lot, time in force Day; its `ClOrdID` is
   the larger of the mark in `--cl-ord-id-file` and the wall clock in
   milliseconds (or `--order-cl-ord-id`), because the exchange refuses a
   repeated one
3. sends one `OrderCancelRequest` once the exchange accepts the order
4. ends the session with `Terminate`

It never repeats a request, never reconnects, and never sends a mass cancel,
which could touch other orders on the same account. When an answer does not
come within `--order-response-timeout-ms` (default 5000), the check ends with
the outcome unknown; a day order then ends with the trading day.

The outcome is in `<profile-id>.summary.json`. Only `placed_and_cancelled`
exits with 0.

| outcome | meaning |
|---|---|
| `placed_and_cancelled` | accepted, then cancelled |
| `order_rejected` | rejected, see `reject_code`; nothing rests |
| `order_filled` | filled before the cancel took effect |
| `order_closed_by_exchange` | the exchange removed the order before the cancel |
| `cancel_rejected` | cancel refused and the order did not fill: it may still rest |
| `order_outcome_unknown` | no answer to the order: it may rest |
| `cancel_outcome_unknown` | no answer to the cancel: the order may still rest |
| `cancel_not_sent` | accepted, but the cancel could not be sent: the order rests |
| `order_not_sent` | refused locally; nothing was sent |
| `session_not_active` | the session never became `Active`; nothing was sent |
| `refused` | configuration or arms refused; nothing was sent |

Choose a price inside the day's limits but far enough from the market that
one lot cannot fill in the second or so the order rests. The endpoint gate
refuses hostnames that contain `moex` or `spectra`, so resolve the TEST name
first and pass its address.

## Order scripts on TEST

Scenario `twime_live_test_order_script` runs a short script of order requests
on one instrument and one account, with the same arms as the order check:

```bash
build/apps/moex_twime_cert_runner \
  --profile-id twime_test_t1 \
  --endpoint-host <TEST gateway address> --endpoint-port <TWIME port> \
  --external-test-endpoint-enabled true \
  --armed-test-network --armed-test-session --armed-test-order-send \
  --credentials-source file --credentials-file <local login file> \
  --scenario-id twime_live_test_order_script \
  --order-script <script file> \
  --order-security-id <SecurityID> --order-account <7-character client code> \
  --cl-ord-id-file <ClOrdID mark file for this login> \
  --output-dir <run folder>
```

One request per line; `#` starts a comment; every line states the result it
expects:

```text
new A buy 5200 day expect=accepted
replace A 5190 expect=replaced
cancel A expect=cancelled
new R sell 5600 day expect=rejected
new S sell 5272 ioc expect=filled
mass-cancel expect=mass-cancelled:2
```

- `new <label> buy|sell <price> day|ioc|fok|gtd:YYYY-MM-DD [qty=N]
  [account=XXXXXXX]` with `expect=accepted|rejected|filled|not-filled`. `qty`
  above 1 needs `--order-max-quantity` (at most 10); `account=` exists to
  check a refusal.
- `cancel <label>` and `replace <label> <price>` act on an earlier order; after
  a replace the label names the new order.
- `cancel-id <OrderID> expect=cancelled|rejected` cancels an order by its
  exchange id, such as one an earlier run left resting.
- `disconnect`, last step only, closes the connection with no `Terminate` and
  no clean-up, as a lost link would. Its orders stay as they are; the summary
  says so. Pass the run folder's `state` to the next run to reconnect with the
  same numbering.
- `mass-cancel` covers only the script's instrument and account.
- A script has at most 200 steps. A request held back by flood control is sent
  again once allowed, and given up after `--order-response-timeout-ms`.

`--cl-ord-id-file` is required for both order scenarios. The file keeps the
login's highest reserved `ClOrdID`, so a later run, or a run after a crash,
never repeats one; keep one file per login and never delete it. The first
`ClOrdID` is the larger of the saved mark and the clock in milliseconds. Only
one process at a time may use the file. `--validate-only` reads it and writes
nothing.

The script sends one request at a time and stops at the first result that
differs from the expected one, or at the first request with no answer within
`--order-response-timeout-ms`, which it never repeats. Whenever it stops it
sends one cancel for each of its own orders still resting, then ends the
session. The summary has each step's outcome, the clean-up, the quantity bought
and sold, and any order that may still rest. Only `passed` exits with 0.

`--hold-ms N` keeps a `twime_live_test_session_heartbeat` session open for N
milliseconds (at most one hour) and fails if it leaves `Active`; the summary
counts the heartbeats each way.

## Prohibited in Phase 2F

- production endpoints
- production profiles
- checked-in credentials
- unattended order flow
- live AlorEngine routing
