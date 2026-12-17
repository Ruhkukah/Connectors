# Full Order Log recording and offline DBN export

Recording is opt-in in the separate FOL executable. It does not change the certified AGGR executable, subscriptions or installation. Build prerequisites: C++20 and Zstd development files (`libzstd-dev` on Debian/Ubuntu; `zstd` on Homebrew). Zstd is linked into the FOL recorder/archive targets only. Only with `--open-interest` (default off), the FOL executable requests the restricted public OI listener `p2repl://FORTS_DEALS_REPL;tables=deal` on its existing connection (no extra router client). This source change is not a live-start authorization.

Add `--open-interest` to enable the shared DEALS listener. In `plaza2 qualify`, that listener supplies OI and live public trade prints to the read-only DTC feed alongside FOL depth. Kairos subscribes to the trades after security definition and combined depth/DEALS readiness. Live delivery begins at the subscription cursor and publishes committed prints. Without the flag the listener inventory is the pre-recorder FOL inventory. The flag is refused for cmd/cancel-only.

Add these options to an otherwise authorized FOL `plaza2 qualify` or `plaza2 run` invocation:

```text
--capture-dir /absolute/path/to/a/new-session-directory
--capture-max-bytes 4294967296
--capture-min-free-bytes 10737418240
```

The directory must not exist. Defaults are a 4 GiB archive budget and a 10 GiB free-space reserve. The selected instruments are the existing `--isin-id` list; recording does not broaden any listener. `cmd` and `--cancel-only` refuse capture options. These flags are not an authorization to start a connection or trade.

The owner copies rows into a preallocated 32-block queue, each block up to 1 MiB. A worker compresses independently decodable Zstd level-1 blocks, rotates segments before 32 MiB and syncs completed writes every second and at rotation/close. The owner polls partial-block flushes every 200 ms, including quiet periods. There is no silent-drop or deletion policy. A full queue, write/sync error or disk limit is an explicit failure. Qualification stops nonzero. A writer engages its kill switch, invalidates FOL authority and requests the existing SIGTERM cancel drain; final exit is nonzero. Normal operator cleanup rules still apply if cancellation or transport fails. Do not treat an incomplete archive or a cached order state as proof of flatness.

This failure policy is intentional when recording is enabled: the process does not continue presenting a book as a successfully recorded feed after capture has failed. The 32 MiB queue is a finite disk-stall budget; its duration depends on encoded admitted bytes per second, not the compressed file size. A prolonged stall can exhaust it. Recovery requires a new capture and process restart after reconciling any orders. Increasing or removing the bound would not establish durability. The recorder retains both UTC and monotonic receipt timestamps; their meaning is not changed to reduce clock calls.

Live `lag_*` metrics exclude the first valid snapshot publication, including a replacement snapshot after invalidation. Its newest order may be old even when snapshot delivery is fast. That publication is reported separately as `snapshot_age_samples`, `snapshot_age_last_ns`, `snapshot_age_max_ns` and `snapshot_age_sum_ns`. Ordinary committed live-update age remains in `lag_*`; neither measure isolates network latency.

## What is retained

Complete application-visible selected-instrument `orders` and `orders_log` payloads and null maps, before exclusions by the book rules. Selected-instrument `FORTS_DEALS_REPL.deal` rows (including `xpos`) and its control callbacks are also recorded. FOL `info`, `sys_events`, OPEN schema descriptors, transaction markers, ONLINE, Close, LifeNum, ClearDeleted and replication-state callbacks are retained in order. The manifest contains the instrument IDs and source revision. Records include source/capture ordinals, UTC/monotonic arrival timestamps and the decoded control metadata. There is no pointer serialization or network-packet capture.

This recorder wraps the **four-table composite FOL listener and, when enabled, the one-table public DEALS OI listener**. The archived numeric ISIN universe and negotiated FOL schemas support standalone book replay. During read-only qualification, the recorder also observes selected metadata on the existing REFDATA listener. The archive contains raw FOL and DEALS rows and the selected REFDATA fields described below. This uses the same listener inventory.

Version 2 `.folz` segments use a 32-byte segment header, independent Zstd chunks with a 32-byte size/count/sequence/checksum header, and 88-byte record envelopes. The OPEN embeds its table and field descriptors in the checksummed stream. Source ordinals can have gaps only because unselected order rows were omitted. After host shutdown, an end record carries clean (0), host-nonzero (1), or capture-failed (2) status and the host exit code. A 40-byte `stop-status.folend` is reserved/synced before startup; finalization updates its identity/checksum/status independently of the data queue, including when that queue has failed. This permits a budget/queue failure to record its stop status without appending after a missing data chunk. A physical disk/sync failure can also prevent this update; it remains incomplete, never claimed clean. The reader checks segment continuity, frame checksums, record lengths/ordinals and the clean end. Missing, damaged, aborted or captures containing invalid raw rows are refused. Listener-error markers withdraw the corresponding generation during replay; they are distinct from archive corruption. No power-loss recovery guarantee is inferred from an ordinary sync test. Keep the original archive when an export is refused.

## Offline commands

```sh
moex_fol_archive replay /path/to/session
moex_fol_archive export-dbn /path/to/session /path/to/new-output.dbn
```

With explicit `--allow-incomplete`, both commands read only the contiguous verified prefix through the last complete, checksummed and structurally validated chunk; they never skip a bad chunk and resume later. Strict rejection remains the default. Reports include `truncated`, `last_good_sequence`, `end_status` and `host_status`; retain this JSON beside derived DBN. The last-good sequence is an archive record ordinal, not an exchange revision. A listener error withdraws its generation; only a fresh committed snapshot can restore it. DBN emits R with MAYBE_BAD_BOOK, followed by a snapshot when available. At an incomplete EOF, uncommitted deltas are discarded and a final MAYBE_BAD_BOOK reset withdraws the last view. Row/schema/field validation is never relaxed; malformed source data still fails. An absent clean end is recoverable with this flag; without a usable manifest and first verified chunk there is no replayable prefix.

These commands do not initialize CGate, load credentials or open a router connection. Replay uses the same FOL book implementation and preserves snapshot/commit visibility. The report gives callback/row/valid-commit counts and the order count at the last valid committed point; Close can invalidate the final live view afterward.

Export writes an exclusive temporary file and publishes the requested output only after full archive validation and file sync. Existing outputs are never overwritten. Output is uncompressed DBN version 3, mixed MBO (56 bytes) and Statistics (80 bytes) records, using the local dataset label `MOEX.FOL`, numeric MOEX ISIN instrument IDs, and publisher 0 (unassigned/local, **not Databento-supplied market data**). DBN metadata has no raw-symbol mapping. Use the original capture for provenance and MOEX replication details.

The exporter replays the real admission rules, emits an initial clear plus snapshot adds only when the book is published, and subsequently emits committed A/M/C book changes. M is the absolute new remaining quantity; C removes the previous remaining quantity. LAST marks the last change for each instrument in a committed batch. Invalidation emits a clear marked MAYBE_BAD_BOOK; a new valid generation starts with a new snapshot. It does not emit unpublished snapshot fragments. The offline exporter inspects changed order IDs rather than cloning the full book on each ordinary commit. Full enumeration is needed only for a new snapshot or a revision-bounded clear. Transaction buffering is capped at one million output changes.

Prices are rescaled exactly from MOEX 1e-5 to DBN 1e-9 units. Unsupported quantities, prices or export-sequence overflow stop export without publishing output. No narrowing, saturation or wraparound is permitted. DBN receive timestamps use the captured commit/ONLINE receipt time at which normalized data becomes visible; raw per-row receipt times remain in the lossless archive. Ordinary updates retain raw `moment_ns`, while reconstructed book snapshots use the instrument's committed snapshot time. Read records in file order; no shared exchange revision or global event-time ordering between the two streams is asserted. Missing timestamps use DBN's undefined sentinel. `ts_in_delta` is undefined, since the feed does not supply the matching-engine send time. DBN sequence is an export ordinal, not MOEX `replRev`.

## REFDATA sidecar and research join

Both the read-only FOL qualifier and recording writer record changes to selected-instrument metadata in `refdata.tsv`. The recorder reserves these bytes against the archive budget, with the same 4 MiB sidecar limit. It syncs the sidecar after host shutdown and then writes its SHA-256 in the archive end record. The first fifteen columns retain numeric `isin_id`, exchange symbol (`isin`), short code, exact `min_step` text, optional decimals (`roundto`), `sess_id`, and instrument/session source revisions and LifeNums. Timestamps record when the FOL owner observed committed metadata in UTC and monotonic time. A row applies strictly after its capture sequence boundary. An unavailable row ends that mapping until a later verified observation. Empty optional fields remain unknown. Cancel-only mode still refuses recording and opens no FOL listener.

New captures use `MOEXFOL_REFDATA_V3`. The first sixteen columns preserve the V2 projected metadata format. V1 and V2 remain readable. V1 has no complete projected terms. Both older versions lack native row evidence.

V3 adds column pairs for `fut_instruments` and `fut_sess_contents` and a final `row_kind`. A `native` record contains exactly one selected instrument row at its REFDATA transaction commit, including successive updates in the same commit, its source LifeNum, and every negotiated column. A `metadata` record describes the committed availability interval and carries the current native rows matched by ISIN, session, revision and LifeNum. Missing rows use empty cells. Only metadata records participate in DBN sequence boundaries.

Each native row begins with SHA-256 of the negotiated inventory (sorted `name,type\n`) followed by `|`. The reader verifies this separately so removing an excluded column still fails. Each native column uses ASCII `name:type:null:raw_hex`, comma-separated in ascending name order. The hex preserves each field's negotiated bytes, including values marked null. For the SHA-256, hash each retained column as `name:type:null:canonical_hex\n`. The hash omits `replRev` and `settlement_price` from both tables, and `state`, `limit_up` and `limit_down` from the session-content table. It retains `replID`, `replAct`, and the instrument and session keys. Fixed strings end before the first NUL and CGate timestamps skip the alignment byte before milliseconds. Inter-field padding contributes no bytes. The parser recomputes both hashes and checks the raw identities against the availability row. Each capture's pinned sidecar digest covers all fields, including columns omitted from the fixed-column hash.

A sparse deletion keeps its original nulls/zeroes in the column bytes. Its outer ISIN and session identify the preceding physical owner of the same table, replID and LifeNum, including bindings created earlier in the current transaction. An explicit tombstone for a retired ID is retained as evidence and cannot delete a replacement. A complete V3 metadata row requires both current witnessed rows, known inventories, equal projected and native session-row physical IDs and matching source revisions/LifeNum. Each preceding witness must match the metadata's complete native bytes.

`full_terms_hex` is a fixed V2 little-endian record, in the field order in `plaza2_full_order_log_refdata.cpp`: three additional `SourceRowProvenance` records, followed by `FullOrderLogDefinitionIdentity`. Each provenance is stream/table u32, revision i64, LifeNum u64, presence u8. Booleans and optional-presence markers are exactly 0/1. Strings use u32 byte length then original bytes; optionals carry the marker then the declared value; instrument legs use a u32 count (at most 64). The identity contains optional `InstrumentSnapshot`, optional `TradingSessionSnapshot`, SESSIONSTATE and INSTRUMENTSTATE LifeNums u64, matching i8 and complete u8. No C++ object padding, float conversion or inferred default substitutes for absent optional terms. Truncated payloads and trailing bytes are refused.

The source-to-field mapping is:

| Retained projected terms | Source columns / derivation |
| --- | --- |
| Contract identifier and description, term, rounding, lot, trade mode, spread flag, tick, tick values, expiry and group | The FOL instrument dictionary owns `isin`, `short_isin`, `name`, `inst_term`, `roundto`, `lot_volume`/`xlot_volume`, `trade_mode_id`, `is_spread`, `min_step`, `step_price`, `step_price_curr`, `last_trade_date` and `group_mask`. Both tables use the same `isin_id` key. |
| Current-day contract and trading terms | Active `fut_sess_contents` owns `sess_id`, `base_contract_code` (matching-engine join), `state`, membership, `signs`, `trade_period_access` and `settlement_price`. Its own tick and lot columns supply the coherent price-band row. The MOEX Plaza II trading manual §2.2.2 designates this as the current trading-day directory and assigns the futures flag 0x200 to this row. |
| Fractional lot units | `xlot_volume` d16.8 when present; otherwise checked integer `lot_volume × 10^8`. Unknown remains optional. |
| `FutureSessionTerms` settlement, limit up/down, tick, lot, row ID/source | Current coherent `fut_sess_contents.settlement_price`, `limit_up`, `limit_down`, `min_step`, lot columns, `replID`, `replRev` and REFDATA LifeNum. The evaluated lower/upper bounds and validity flags are retained too. |
| Base-contract ID, quotation currency, ASTS board and join status/source | Unambiguous committed `fut_vcb.base_contract_id`, `base_contract_code`, `curr`, `board_md`; unresolved/ambiguous join status is retained. |
| Instrument current status / binding / epoch | Committed `FORTS_INSTRUMENTSTATE_REPL.instrument_state.public_state`; binding and epoch derive from its committed `sys_events.sess_id` and current REFDATA membership. |
| Session ID, begin/end, state, evening/morning flags and begin/end, settlement/clearing/calculation/margin timestamps | `FORTS_REFDATA_REPL.session`: `sess_id`, `begin`, `end`, `state`, `eve_on`, `eve_begin`, `eve_end`, `mon_on`, `mon_begin`, `mon_end`, `settl_sess_begin`, `clr_sess_begin`, `settl_price_calc_time`, `settl_sess_t1_begin`, `margin_call_fix_schedule`. Values retain the projector's timestamp representation. |
| Session current status and known flag | Committed `FORTS_SESSIONSTATE_REPL.session_state.public_state` / row presence; the identity separately retains SESSIONSTATE and INSTRUMENTSTATE LifeNums, so equal status values after a generation change are not treated as harmless. |
| Matching engine | The committed instrument/base-contract `instr2matching_map` join. |
| All source provenance | Definition source, `fut_instruments`, `fut_sess_contents`, `session`, `fut_vcb`: stream/table/presence, `replRev`, and LifeNum; nested coherent future terms retain their row/source as well. |
| Other `InstrumentSnapshot` fields (`kind`, parent/option IDs, put/strike, legs) | The existing committed projector fields are retained without narrowing. They normally remain empty/default for the supported outright futures path; that does not extend admission to other instrument classes. |

For a FOL client with a complete definition, compare both fixed-column V3 digests and the projected identity on a metadata change. An active re-publication can advance either table's revision and switch the last-writer provenance to that table. Session and instrument status values may change. The session status stream can also initialize the session state. The instrument's two projected copies of `fut_sess_contents.state` require a new revision of that row. The status streams carry the current trading status independently. A missing proof, changed fixed column, VCB change, new session or LifeNum, or any other changed projected term requires a fresh definition. Old sidecars without both native-row proofs cannot establish this equivalence.

An active `fut_sess_contents` re-publication may move the settlement price or the upper and lower limit offsets. Both snapshots must have valid bounds that exactly recompute from those terms. The instrument's projected settlement price must agree with the session terms. A missing, invalid or inconsistent band, a changed tick value, or a concurrent change to another fixed column revokes the definition. The 701 reason distinguishes limits, status, a combined change and revision alone.

The phase transition acknowledges the change with DTC 700 and 701 on the same connection. The 700 contains the committed session and instrument status. The 701 gives the change category, revision and changed values. A client that loses its definition receives the changed native column names and values when both rows are available. Review one complete day of recorded native rows before packaging the phase policy for a writer. Clearing step prices, settlement clearing prices, deposits and negotiated extension columns remain strict.

Strict export verifies the sidecar version against the capture pin, checks coverage of the numeric DBN instrument IDs, and writes `OUTPUT.dbn.refdata.json` alongside the DBN. The companion binds the DBN SHA-256, capture identity and source SHA, original TSV and its digest, and the equivalent DBN sequence boundary for each TSV row. Verify the pair by hash before joining. For each instrument and record, use the most recent row whose boundary precedes that DBN sequence. Exclude records counted in `unjoined_dbn_records` from metadata-dependent research. Old captures without a sidecar can still be exported and carry no verified mapping companion.

The lossless archive retains crossed-book commits and their prints. The DTC display pauses on a crossing and resumes with a fresh book. Its independent trade cursor catches up after the crossing or explicitly retires the subscription on loss.

## Deliberate differences from the lossless archive

MBO omits source table and replication identities and revisions, `sess_id`, xstatus flags, original quantity, iceberg initialization fields, native control messages, schema/null maps and raw bytes. Excluded rows remain in the lossless capture. Book fills affect remaining quantity through M or C. Trade prints come from the committed online `FORTS_DEALS_REPL.deal` rows and are emitted as MBO action T with their captured commit receipt time and exchange `moment_ns`. A print carries its exact price and quantity. Side is B or A when MOEX active/passive flags establish the aggressor, otherwise N. The order ID is zero because the exported print does not identify a verified aggressor order. Each trade print is a separate event with LAST set.

Only the export summary reports `trade_prints`, the count of emitted MBO T records. A capture without DEALS, a legacy OI-only DEALS schema, or a DEALS generation that never reaches ONLINE contributes zero trade prints. A partially present or malformed trade schema fails validation. Pre-ONLINE snapshot rows are used for deduplication and remain in the raw capture. They contribute no prints, and an interrupted or uncommitted DEALS transaction also contributes none. Count T records for the trade tape. M and C remain book updates.

Open interest comes from the separately restricted `FORTS_DEALS_REPL.deal.xpos` source. The consumer validates `xpos` as `i8` plus required session, instrument, trade identity, replication and nanosecond-time fields at OPEN, and reads selected-instrument values only. The first completed snapshot supplies the latest observed OI per instrument. After ONLINE, **every live OI observation in each completed transaction** is exported, including multiple changes within one batch. Interrupted/uncommitted observations are hidden. Revision-bounded housekeeping does not undo the latest published OI observation; a generation change or Close withdraws live availability until a new snapshot. There is no fabricated zero or derivation from orders/fills. Offline DBN Statistics uses `stat_type=9`, raw signed 64-bit `quantity`, and `ts_ref` equal to the observation's `moment_ns`; values conflicting with the DBN undefined sentinel are refused. Consumers must not infer continuous availability by forward-filling observations through a source disconnect; the original archive preserves those lifecycle boundaries. Initial historical trades are preserved raw, but OI normalization starts with the snapshot's latest value rather than replaying all pre-ONLINE history.

DBN layout references: [official MboMsg](https://github.com/databento/dbn/blob/main/rust/dbn/src/record.rs), [metadata encoder](https://github.com/databento/dbn/blob/main/rust/dbn/src/encode/dbn/sync.rs), [flags](https://github.com/databento/dbn/blob/main/rust/dbn/src/flags.rs).

## Load and retention limits

A successful offline load is implementation evidence, not native R7 qualification or a production capacity guarantee. The earlier prototype's 300k/s workload was stopped by a shared-host CPU-pressure guard while pinned to one low-priority core; this is not a demonstrated transport loss, but sustained 300k/s remains unproven. Choose a dedicated capacity/retention budget and measure actual traffic, burst backlog, sync tails and downstream clients before production. The archive budget bounds growth; it does not reserve filesystem capacity against other processes. No moving release pointer or deployment is part of this change.

The idle worker wait is 1 ms. A SIGTERM-stopped qualify returns 0 after orderly shutdown and writes a clean end; fake executable regression covers this. A writer recorder-failure regression has two Working orders, a bounded-record capture failure, kill switch, private cancel confirmations for both orders, completed drain, and exit 3. This is offline evidence, not proof of native emergency cancellation. The read-only qualifier records the REFDATA sidecar described above.

## COMMON source evaluation

The vendor SPECTRA9.12.0 `cgate/scheme/SPECTRA9.12.0/common.ini`, section `[table:CustReplScheme:common]`, declares `field=xpos,i8` (current open positions), with `sess_id,i4` and `isin_id,i4`. The checked vendor archive SHA-256 is `73fb651459fdb1420f82f684e7c2fc3dbaa20dac085f9ff83fdc38fc35e16d61`. COMMON provides per-instrument statistics rather than replaying every session deal, making it the candidate for cheaper startup and quiet-instrument OI. Its update cadence and native T0 OPEN schema still need validation; this check used the vendor bundle, whose header says prod, without a native connection. The partitioned candidate opens a separate advisory COMMON listener. Captured OI and DBN trade prints still use DEALS.

## Offline ORDLOG gap evidence

The offline planner takes the original capture directory and matching ID.

    moex_fol_archive plan-backfill CAPTURE_DIR MATCH_ID [ORDLOG_LIFENUM [REOPEN_SEQUENCE]]

Both boundary Open records must name the same requested ORDLOG and ORDBOOK matching services. An unsuffixed or unstamped boundary cannot supply a recovery plan. Unrelated earlier generations may use other services. The planner derives ORDLOG LifeNum from committed composite info in both generations. An explicit LifeNum is an assertion. An unlabeled composite LifeNum event cannot substitute for that evidence and invalidates an online generation. If the vendor withholds the info row, planning refuses. The first recorded composite reopen is selected by default. Pass --reopen-sequence N after MATCH_ID to select a specific reopen while deriving LifeNum. Use this command to find the Open sequences and recorded service pairs.

    moex_fol_archive list-opens CAPTURE_DIR

The cursor starts at the earlier of two committed, post-ONLINE transactions before the reopen. The second transaction supplies the left overlap witness. The first observed committed ORDLOG transaction after the next ONLINE supplies the right witness. Both sides must have increasing revisions in the same order session. The report contains capture identity, witness commit sequences, revisions, and normalized row digests.

Use the offline checker with a separate, clean capture of one raw orders_log listener generation and the same selected instruments.

    moex_fol_archive check-backfill CAPTURE_DIR RECOVERY_DIR MATCH_ID [ORDLOG_LIFENUM [REOPEN_SEQUENCE]]

For an externally collected archive, verify the matching against launch evidence. The verifier requires exact overlap on both committed rows and generation evidence. The collector records the requested matching, revision and LifeNum in the manifest. CGate sends no LifeNum notification when the request matches its current generation. A contradictory native LifeNum fails verification. Reports identify the captures with strings and set archive_repaired to false. Keep the original capture and its independent DEALS coverage. The recovery artifact is evidence for check-backfill. Ordinary replay and DBN export refuse it.

The separate moex_fol_backfill_collector executable supports read-only TEST collection in an explicitly authorized window. Run it on Linux after the writer stops, with the registered writer's existing --writer-state path. Native writer, cancel-only, qualify, comparison probe, and collector share a machine-local exclusive lock for the entire connection. The numeric router port is the lock key, so localhost aliases contend. The collector also holds the existing writer state lock and checks for established loopback ORDLOG connections from older clients. Keep clients that predate the shared lock stopped throughout the window. Verify the TEST profile and allow the router to warm up. Pass --test-live, --seconds (at most 900), and --not-after as an absolute Unix UTC timestamp in seconds. Use an external shutdown deadline because a vendor call may block. Secrets come from environment variables.

All lock-aware clients must see the same `/tmp` namespace. Check `PrivateTmp` before running any of them under systemd. The rehearsal pin `231d3560` predates the shared router lock. Enforce a single client on port 4102 by operator preflight when using that pin. Before switching clients, verify the previous process exited and the router has zero established client connections.

The collector writes to a new recovery directory with a 4 GiB storage budget and a two-million-callback limit. It finishes as soon as both witnesses are committed and the transaction is closed, even before ONLINE. A trailing transport Close after both commits preserves the completed proof. It fails if replication passes either unseen witness, if the retained history is cleared beyond the start revision, or if the listener fails before completion. The recorder keeps rejected selected rows in the failed artifact for diagnosis. Before relying on recovery, qualify the restricted URL, exact resume handshake, revision retention and event framing on TEST. A LifeNum change or a rotated current-day snapshot may make a gap unrecoverable. A start-of-day fallback and archive stitching remain outside this implementation.

Archive JSON reports FOL and DEALS lifecycle counts separately in `fol_coverage` and `deals_coverage`. Existing strict replay and export still refuse an incomplete archive.

## Live-lag maximum correlation

Both FOL runner modes and the comparison probe report `lag_max_observed_utc_ns`,
`lag_max_exchange_moment_ns` and `lag_max_isin_id` alongside `lag_max_ns`. These identify
the first committed sample establishing the current live-lag maximum. A smaller later
sample leaves that identity intact. Initial/recovered snapshot age is counted separately
and never supplies the live-lag maximum timestamp. These diagnostics do not change
admission, book publication or the clock-tolerance gate.

Session schedule fields use the projector's integer UTC seconds. The FOL
provenance-only exception therefore also requires proof that each native schedule
value is exactly representable at that precision (or is the native all-zero
sentinel), and that `eve_on`/`mon_on` are exactly0 or1. Fractional timestamps,
missing precision proof or unsupported boolean values retain strict disconnects;
they are not silently treated as unchanged. This does not alter raw FOL capture
or the existing projector used by AGGR.
