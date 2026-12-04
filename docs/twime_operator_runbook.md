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
  --output-dir <run folder>
```

Add `--validate-only` to check the arms and the order without connecting.

The check:

1. establishes the session and waits until it is `Active`
2. sends one `NewOrderSingle` for one lot, time in force Day; its `ClOrdID` is
   the wall clock in milliseconds unless `--order-cl-ord-id` is given, because
   the exchange refuses a repeated one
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

## Prohibited in Phase 2F

- production endpoints
- production profiles
- checked-in credentials
- unattended order flow
- live AlorEngine routing
