# TWIME Operator Runbook

Phase 2F is still test-only.

## Safe defaults

- localhost is allowed without arming
- external TEST endpoints require `--armed-test-network`
- starting a real external session requires `--armed-test-session`
- sending an order requires `--armed-test-order-send` on top of the session
  arms, including on localhost. Both the live order check and live order scripts can send orders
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

- `new <label> buy|sell <price> day|ioc|fok|boc|gtd:YYYY-MM-DD [qty=N]
  [account=XXXXXXX] [flags=nocheck|ncc|nocheck+ncc] [display=N [variance=N]
  [iceberg=x]]` with `expect=accepted|rejected|filled|not-filled`. `qty` above
  1 needs `--order-max-quantity` (at most 1000, for iceberg orders); `account=`
  exists to check a refusal. `display=` makes an iceberg order (Day or GTD; BOC
  needs `iceberg=x`). A FOK refused with reason 4103 counts as `not-filled`.
- `cancel <label> [flags=F]` and `replace <label> <price> [qty=N] [flags=F]`
  act on an earlier order; after a replace the label names the new order.
- `cancel-id <OrderID> [flags=F] [iceberg=yes] expect=cancelled|rejected`
  cancels an order by its exchange id, such as one an earlier run left resting.
- `wait <seconds>` (1 to 120) sends nothing for that long, for example to keep
  an order resting; the run's time limit includes every wait.
- `disconnect`, last step only, closes the connection with no `Terminate` and
  no clean-up, as a lost link would. Its orders stay as they are; the summary
  says so. For a one-lot drill with a single accepted order followed by
  `disconnect`, verify the resting order independently. Seal a new plan with
  just `cancel-id <OrderID> expect=cancelled` in its only order script.
  Pass the prior run directory as the fifth argument to `seal.sh` to pin the
  session snapshot. Use the same login, account, profile and mark. The runner
  copies that snapshot once. If a cancel is refused or unconfirmed, reconcile
  before taking further action. A new process cannot infer previous attempts.
- `mass-cancel` covers only the script's instrument and account;
  `mass-cancel all-futures|all-options|all-multilegs` covers every instrument
  of that kind on the account, and `mass-cancel-by-limit` a whole limit. Leave
  these broad forms out of any run that does not need them. MOEX accepts
  `mass-cancel-by-limit` only from a Clearing Firm or Brokerage Firm login; a
  client login gets code 4169.
- A script has at most 200 steps. A request held back by flood control is sent
  again once allowed, and given up after `--order-response-timeout-ms`.

`--cl-ord-id-file` is required for both order scenarios. The file keeps the
login's highest reserved `ClOrdID`, so a later run, or a run after a crash,
never repeats one; keep one file per login and never delete it. The first
`ClOrdID` is the larger of the saved mark and the clock in milliseconds. Only
one process at a time may use the file. `--validate-only` reads it and writes
nothing. A missing file stops the run, because a lost, restored or alternate
mark could repeat IDs; only a login's very first order run adds
`--cl-ord-id-file-create`.

The script sends one request at a time and stops at the first result that
differs from the expected one, or at the first request with no answer within
`--order-response-timeout-ms`, which it never repeats. Whenever it stops it
sends one cancel for each of its own orders still resting, then ends the
session. These clean-up cancels are the only requests beyond the written
script; the log marks each one so. The summary has each step's outcome, the clean-up, the quantity bought
and sold, and any order that may still rest. Only `passed` exits with 0.

`--hold-ms N` keeps a `twime_live_test_session_heartbeat` session open for N
milliseconds (at most one hour) and fails if it leaves `Active`; the summary
counts the heartbeats each way and gives the largest and 99th-percentile gap
between heartbeats each way (`hold_sent_gap_max_ms` and the rest, measured at
the hold's 10 ms poll). `--keepalive-ms` sets the interval asked of the
exchange (default 1000); heartbeats go out at half of it.

## Sealed deployments

`scripts/twime/` runs TEST sessions only from a sealed deployment, so the
binary, the checks, the command line and the order scripts that ran can be
proved afterwards:

1. Build from a commit; the build folder holds the runner, `COMMIT` (the full
   SHA) and `BINARY.sha256`.
2. On the host, write `twime_ops.conf` from `twime_ops.conf.example` (work
   folder, login file, the login's one ClOrdID mark, account, endpoints) and a
   plan of allowed entries, one per line:
   `order <name> <t0|t1> order-scripts/<file> <SecurityID> <max qty>` or
   `hold <name> <t0|t1> <hold ms> <keepalive ms>`.
3. `scripts/twime/seal.sh <build> <seal name> <plan> <twime_ops.conf>` copies
   the scripts, settings, plan and order scripts into `<build>/seal-<name>/`,
   writes `MANIFEST` (commit, runner sha256, every file's sha256) and makes the
   folder read-only. It refuses a build without a commit, a plan marked
   `DRAFT`, and an existing seal name: new prices mean a new seal.
4. `GO="<owner's own start message>" TERM_AT=<epoch seconds>
   <build>/seal-<name>/run.sh <entry>` runs the pre-flight, then the entry with
   a command line built only from sealed files, and sends TERM at the earlier of
   `TERM_AT` and the entry's own limit. `DRY_RUN=1` prints the command line and
   starts nothing. Each run folder's `launch.txt` records the owner's words, the
   MANIFEST sha256 and the exact command line.
5. Logins stay at least 5 s apart: before starting, `run.sh` waits until 5 s
   after the newest session log on the host was last written (any T0 or T1
   run, since both share one login) and records the pause in `launch.txt`.
   MOEX refuses a login within a second of the previous one with
   `TooFastReconnect`. A dry run reports the pause without waiting.

The pre-flight refuses: any sealed file, the runner or the settings differing
from `MANIFEST`, or a file added to the seal; an endpoint name not resolving to
its address, or a production address; a login file that is missing, empty or
not mode 600; a missing ClOrdID mark, or a mark below the ledger
(`<mark>.ledger`, appended after every order run) or not above a ClOrdID used
in a recent run; less than 1 GB free; an unsynchronised clock; another TWIME
runner. Prove flat with a fresh session (`order-scripts/flat.txt`, one entry
per instrument, or `flat-all-futures.txt` for every futures instrument of the
account, expecting 0) and, independently, the FAST ORDERS-LOG showing none of
the login's orders active.

Plans in `scripts/twime/plans/`: `monday.plan` ran on 14 and 15 Dec 2026;
`all-futures.plan` (one order, cancelled by a mass cancel over all futures, then
the all-futures flat proof) has its 16 Dec 2026 price; `by-limit.plan` stays
`DRAFT` until MOEX gives the login firm rights.

## Prohibited in Phase 2F

- production endpoints
- production profiles
- checked-in credentials
- unattended order flow
- live AlorEngine routing

## Offline preparation

`scripts/twime/ioc_pair.py` selects from approved outright futures using synchronized FAST book and order data. Callers must verify receiver identity and account scope, enforce the attempt ledger and deadline, seal the candidate, then recheck the same instrument before any submission. The module never submits orders.

Use `python3 scripts/twime/cert_export.py INPUT.cert.log NEW_PRIVATE_FILE` for a message-only review copy. Keep both files private. The copy still contains order and account fields. Review the applicable scenarios and exchange format before submitting anything.
