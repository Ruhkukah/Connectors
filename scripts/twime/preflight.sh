#!/bin/sh
# usage: <build>/seal-<name>/preflight.sh [plan entry]
# Read-only checks before any TWIME start; run.sh calls it before every run. Prints one line per check and stops
# at the first failure. Never prints the login.
set -eu
S=$(cd "$(dirname "$0")" && pwd)
TWIME_FAIL_PREFIX="PREFLIGHT FAIL"
. "$S/lib.sh"
ENTRY=${1:-}

# 1. The seal: commit, runner and every sealed file match MANIFEST, and nothing was added.
[ -f "$S/MANIFEST" ] || fail "no MANIFEST in $S: run only from a folder made by seal.sh"
grep -Eq '^commit [0-9a-f]{40}$' "$S/MANIFEST" || fail "MANIFEST has no commit"
BINARY="$S/../moex_twime_cert_runner"
[ -x "$BINARY" ] || fail "no runner next to the seal"
[ "$(sha256_of "$BINARY")" = "$(awk '$1 == "binary" { print $2 }' "$S/MANIFEST")" ] ||
    fail "the runner differs from the sealed sha256"
SEALED=$(awk '$1 == "file" { print $3 }' "$S/MANIFEST" | LC_ALL=C sort)
PRESENT=$(cd "$S" && find . -type f ! -name MANIFEST | sed 's#^\./##' | LC_ALL=C sort)
[ "$SEALED" = "$PRESENT" ] || fail "the seal folder's files differ from MANIFEST (added or removed)"
awk '$1 == "file" { print $2, $3 }' "$S/MANIFEST" | while read -r sha f; do
    [ "$(sha256_of "$S/$f")" = "$sha" ] || { echo "PREFLIGHT FAIL: $f differs from its sealed sha256"; exit 1; }
done || exit 1
echo "ok: seal intact, commit $(awk '$1 == "commit" { print substr($2, 1, 12) }' "$S/MANIFEST"), runner $(awk '$1 == "binary" { print substr($2, 1, 12) }' "$S/MANIFEST")"

# 2. The settings and the endpoint(s).
load_conf "$S"
cd "$WORK_DIR" || fail "cannot enter WORK_DIR"
if [ -n "$ENTRY" ]; then
    LINE=$(plan_line "$S" "$ENTRY")
    [ -n "$LINE" ] || fail "no entry '$ENTRY' in the sealed plan"
    ENVS=$(echo "$LINE" | awk '{ print $3 }')
else
    ENVS=$(sed 's/#.*//' "$S/plan" | awk 'NF { print $3 }' | sort -u)
fi
for env in $ENVS; do
    endpoint_for "$env"
    [ "$(resolve_ipv4 "$EP_NAME")" = "$EP_IP" ] || fail "$env endpoint differs from its address"
    echo "ok: $env endpoint matches"
done

# 3. The login file.
[ -f "$LOGIN_FILE" ] || fail "login file missing"
[ "$(file_mode "$LOGIN_FILE")" = 600 ] || fail "login file mode is not 600"
[ -s "$LOGIN_FILE" ] || fail "login file empty"
echo "ok: login file present, mode 600"

# 4. The login's one ClOrdID mark: present, writable, and not behind anything used before.
[ -f "$MARK_FILE" ] || fail "ClOrdID mark file $MARK_FILE is missing; never recreate it silently (ClOrdIDs could repeat)"
[ -w "$MARK_FILE" ] || fail "ClOrdID mark file is not writable"
MARK=$(mark_value "$MARK_FILE")
[ -n "$MARK" ] || fail "ClOrdID mark file has no reserved_up_to value"
if [ -f "$MARK_FILE.ledger" ]; then
    LAST=$(tail -1 "$MARK_FILE.ledger" | sed -n 's/.*reserved_up_to=\([0-9][0-9]*\).*/\1/p')
    if [ -n "$LAST" ] && [ "$MARK" -lt "$LAST" ]; then
        fail "ClOrdID mark $MARK is below the ledger's last $LAST: restored or alternate mark file"
    fi
fi
# The newest order runs' logs (hold logs carry no ClOrdID).
USED=$(ls -t "$RUNS_DIR"/*/*.cert.log 2>/dev/null | head -10 | while read -r log; do
    grep -o 'ClOrdID [0-9][0-9]*' "$log" | cut -d' ' -f2
done | sort -n | tail -1)
if [ -n "$USED" ] && [ "$MARK" -le "$USED" ]; then
    fail "ClOrdID mark $MARK is not above ClOrdID $USED used in a recent run: restored or alternate mark file"
fi
echo "ok: ClOrdID mark $MARK_FILE present, writable, ahead of the ledger and recent runs"

# 5. The host.
FREE=$(df -Pk . | awk 'NR == 2 { print $4 }')
[ "$FREE" -gt 1048576 ] || fail "less than 1 GB free"
echo "ok: $((FREE / 1024)) MB free"
if [ "$CHECK_NTP" = yes ]; then
    [ "$(timedatectl show -p NTPSynchronized --value 2>/dev/null)" = yes ] || fail "clock not NTP-synchronised"
    echo "ok: clock NTP-synchronised"
fi
! pgrep -x moex_twime_cert >/dev/null || fail "another TWIME runner is running (two sessions on one login push each other off)"
echo "ok: no other TWIME runner"
echo "PREFLIGHT OK $(msk_time) MSK seal=$(basename "$S") manifest=$(sha256_of "$S/MANIFEST" | cut -c1-12)${ENTRY:+ entry=$ENTRY}"
