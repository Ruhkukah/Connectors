#!/bin/sh
# usage: GO="<owner's own words>" TERM_AT=<epoch seconds> [DRY_RUN=1] <build>/seal-<name>/run.sh <plan entry>
# Runs one entry of the sealed plan on TEST: pre-flight first, then the runner with a command line built only from
# sealed files (settings, plan line, this script), and a TERM at the earlier of TERM_AT and the entry's own limit.
# DRY_RUN=1 runs the pre-flight and prints the command line without starting anything.
set -eu
S=$(cd "$(dirname "$0")" && pwd)
TWIME_FAIL_PREFIX="RUN REFUSED"
. "$S/lib.sh"
[ $# -eq 1 ] || fail "usage: GO=... TERM_AT=<epoch> run.sh <plan entry>"
ENTRY=$1
DRY=${DRY_RUN:-0}
[ -n "${GO:-}" ] || fail "GO must quote the owner's own start message"
echo "${TERM_AT:-}" | grep -Eq '^[0-9]+$' || fail "TERM_AT must be an absolute time in epoch seconds"
NOW=$(date +%s)
[ "$TERM_AT" -gt $((NOW + 30)) ] || fail "TERM_AT is less than 30 s away"
[ "$TERM_AT" -le $((NOW + 43200)) ] || fail "TERM_AT is more than 12 hours away"

"$S/preflight.sh" "$ENTRY" || exit 1
load_conf "$S"
cd "$WORK_DIR"
set -- $(plan_line "$S" "$ENTRY")
KIND=$1
ENV=$3
endpoint_for "$ENV"
BINARY="$S/../moex_twime_cert_runner"
COMMON="--profile-id twime_test_$ENV --endpoint-host $EP_IP --endpoint-port $EP_PORT --external-test-endpoint-enabled true --armed-test-network --armed-test-session --credentials-source file --credentials-file $LOGIN_FILE"
R="$RUNS_DIR/$ENV-$ENTRY-$(TZ=Europe/Moscow date +%Y%m%d-%H%M%S)"
case "$KIND" in
    order)
        SCRIPT="$S/$4"
        WAITS=$(sed 's/#.*//' "$SCRIPT" | awk '$1 == "wait" { total += $2 } END { print total + 0 }')
        LIMIT=$((180 + WAITS))
        ARGS="$COMMON --armed-test-order-send --scenario-id twime_live_test_order_script --order-script $SCRIPT --order-security-id $5 --order-account $ACCOUNT --order-max-quantity $6 --cl-ord-id-file $MARK_FILE --output-dir $R"
        ;;
    hold)
        LIMIT=$(($4 / 1000 + 120))
        ARGS="$COMMON --scenario-id twime_live_test_session_heartbeat --hold-ms $4 --keepalive-ms $5 --output-dir $R"
        ;;
esac
DEADLINE=$((NOW + LIMIT))
[ "$DEADLINE" -le "$TERM_AT" ] || DEADLINE=$TERM_AT

if [ "$DRY" = 1 ]; then
    echo "DRY RUN, nothing started. TERM at $(msk_time "$DEADLINE") MSK. Command line:"
    echo "$BINARY $ARGS"
    exit 0
fi

mkdir -p "$R"
{
    echo "start $(msk_time) MSK, TERM at $(msk_time "$DEADLINE") MSK (owner TERM_AT $(msk_time "$TERM_AT"))"
    echo "owner_go=\"$GO\""
    echo "seal=$S manifest_sha256=$(sha256_of "$S/MANIFEST")"
    echo "entry=$(plan_line "$S" "$ENTRY")"
    echo "argv=$BINARY $ARGS"
} > "$R.launch.txt"
OOM=""
[ -w /proc/self/oom_score_adj ] && OOM="echo 1000 > /proc/self/oom_score_adj && "
SETSID=""
command -v setsid >/dev/null 2>&1 && SETSID=setsid
$SETSID nohup sh -c "${OOM}exec nice -n 10 $BINARY $ARGS" > "$R.stdout.log" 2>&1 < /dev/null &
PID=$!
echo "pid=$PID" >> "$R.launch.txt"
$SETSID nohup sh -c "while [ \$(date +%s) -lt $DEADLINE ]; do kill -0 $PID 2>/dev/null || exit 0; sleep 1; done; ps -p $PID -o comm= 2>/dev/null | grep -q moex_twime_cert && kill -TERM $PID && echo TERM sent" > "$R.watchdog.log" 2>&1 < /dev/null &
set +e
wait $PID
CODE=$?
set -e
echo "exit=$CODE at $(msk_time) MSK"
cat "$R.stdout.log"
cat "$R"/*.summary.json 2>/dev/null || true
echo
grep -h "order-script:" "$R"/*.cert.log 2>/dev/null || true
grep -h -E "^(OUT|IN) " "$R"/*.cert.log 2>/dev/null | grep -v -E "Sequence|Establish" | cut -c1-300 || true
if [ "$KIND" = order ]; then
    echo "$(date -u +%Y-%m-%dT%H:%M:%SZ) reserved_up_to=$(mark_value "$MARK_FILE") run=$R" >> "$MARK_FILE.ledger"
fi
echo "login occurrences: $(cat "$R"/* "$R.stdout.log" 2>/dev/null | grep -c -F "$(tr -d '\n' < "$LOGIN_FILE")" || true)"
exit $CODE
