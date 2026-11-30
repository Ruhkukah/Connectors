# Selected capture snapshot admission

Archive-only event kind 10 preserves the fact that a filtered orders snapshot row was observed before ONLINE. It has no row payload or nulls, names the bound orders table, and carries unsigned_value=1 for unframed or 0 for framed. Source sequence and receipt clocks retain its causal position. At most one witness per framing form is emitted between resets. No unrelated instrument values are retained.

The strict reader validates stream, table, empty payload/schema and flag range. The FOL core accepts it only before ONLINE and only with matching transaction framing. It sets snapshot_seen and, for unframed input, unframed_snapshot; it never creates an order or publishes before ONLINE. Close resets the book. Native recorder input refuses this archive-only event. Native runtime never emits it; AGGR paths have no new behaviour. The shared runtime header gains only the enum constant.

Old captures remain readable and are not given inferred witnesses. Old readers reject the unknown marker rather than silently produce an invalid reconstruction. Historical November30 early depth coverage remains partial. This change cannot repair data that was not recorded.

Regression fixture covers MAX orders/info clears, filtered unframed snapshot followed by framed selected log rows, selected snapshot, framed filtered snapshot, missing evidence, empty valid snapshot, interrupted snapshot, exact epoch/revision/level equality, hidden pre-ONLINE commits and post-ONLINE marker refusal. Existing framing/schema/corruption/failure checks remain strict.
