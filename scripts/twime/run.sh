#!/bin/sh
# usage: GO="<owner's own words>" TERM_AT=<epoch seconds> [DRY_RUN=1] <build>/seal-<name>/run.sh <plan entry>
# Runs one entry of the sealed plan on TEST: pre-flight first, then the runner with a command line built only from
# sealed files (settings, plan line, this script), and a TERM at the earlier of TERM_AT and the entry's own limit.
# Logins stay at least SESSION_GAP_S seconds apart (see below).
# DRY_RUN=1 runs the pre-flight and prints the command line without starting anything.
set -eu
umask 077
set -f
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
if [ "$DRY" != 1 ] && [ -d /proc/self ]; then
    python3 -IB -c 'import os, signal; os.close(os.pidfd_open(os.getpid())); signal.pidfd_send_signal' ||
        fail "Linux pidfd watchdog unavailable"
    exec 9<.
    flock -n 9 || fail "another session owns this TWIME work directory"
    ! pgrep -x moex_twime_cert >/dev/null || fail "another TWIME runner is running"
fi
set -- $(plan_line "$S" "$ENTRY")
KIND=$1
ENV=$3
endpoint_for "$ENV"
PROFILE="twime_test_$ENV"
if [ "$KIND" = hold ] && [ "${6:-}" = recovery ]; then
    [ "$ENV" = t0 ] && [ "$7" -ne "$T0_PORT" ] && [ "$7" -ne "$T1_PORT" ] || fail "expected a distinct T0 Recovery port"
    EP_PORT=$7
    PROFILE=twime_test_t0_recovery
fi

# MOEX refuses a login that comes too soon after the previous session (EstablishmentReject TooFastReconnect: TWIME
# allows at most one connection attempt a second; on 14 Dec 2026 a login 0.75 s after the last one was refused).
# Start no session until SESSION_GAP_S seconds after the newest session log here was last written. T0 and T1 share
# one login, so every earlier run counts.
SESSION_GAP_S=5
PAUSE=0
set +f
LAST_LOG=$(ls -t "$RUNS_DIR"/*/*.cert.log "$RUNS_DIR"/*.stdout.log 2>/dev/null | head -1)
if [ -n "$LAST_LOG" ]; then
    AGO=$(($(date +%s) - $(file_mtime "$LAST_LOG")))
    [ "$AGO" -ge "$SESSION_GAP_S" ] || PAUSE=$((SESSION_GAP_S - AGO))
    [ "$PAUSE" -le "$SESSION_GAP_S" ] || PAUSE=$SESSION_GAP_S
    PAUSE_NOTE="last session log $LAST_LOG written $AGO s ago; pause before login: $PAUSE s"
else
    PAUSE_NOTE="no earlier session log in $RUNS_DIR; pause before login: 0 s"
fi
echo "$PAUSE_NOTE"
if [ "$PAUSE" -gt 0 ] && [ "$DRY" != 1 ]; then
    sleep "$PAUSE"
    ! pgrep -x moex_twime_cert >/dev/null || fail "another TWIME runner started during the pause"
fi
NOW=$(date +%s)
[ "$TERM_AT" -gt "$NOW" ] || fail "TERM_AT passed during the pause"

BINARY="$S/../moex_twime_cert_runner"
COMMON="--profile-id $PROFILE --endpoint-host $EP_IP --endpoint-port $EP_PORT --external-test-endpoint-enabled true --armed-test-network --armed-test-session --credentials-source file --credentials-file $LOGIN_FILE"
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
        if [ $# -gt 5 ]; then ARGS="$ARGS --replay-mode $6"; fi
        ;;
esac
DEADLINE=$((NOW + LIMIT))
[ "$DEADLINE" -le "$TERM_AT" ] || DEADLINE=$TERM_AT

PUBLIC_ARGS=$(printf '%s\n' "$ARGS" | sed -E 's/(--order-account|--endpoint-host|--credentials-file) [^ ]+/\1 [REDACTED]/g')
if [ "$DRY" = 1 ]; then
    echo "DRY RUN, nothing started. TERM at $(msk_time "$DEADLINE") MSK. Command line:"
    echo "$BINARY $PUBLIC_ARGS"
    exit 0
fi

mkdir "$R"
if [ -f "$S/resume.state" ]; then
    mkdir "$RUNS_DIR/.resumed-$(sha256_of "$S/resume.state")" || fail "resume already attempted"
    mkdir "$R/state"
    cp "$S/resume.state" "$R/state/twime_test_$ENV.state"
    chmod 600 "$R/state/twime_test_$ENV.state"
fi
{
    echo "start $(msk_time) MSK, TERM at $(msk_time "$DEADLINE") MSK (owner TERM_AT $(msk_time "$TERM_AT"))"
    echo "owner_go=\"$GO\""
    echo "seal=$S manifest_sha256=$(sha256_of "$S/MANIFEST")"
    echo "entry=$(plan_line "$S" "$ENTRY")"
    echo "$PAUSE_NOTE"
    echo "argv=$BINARY $PUBLIC_ARGS"
} > "$R.launch.txt"
OOM=""
[ -w /proc/self/oom_score_adj ] && OOM="echo 1000 > /proc/self/oom_score_adj && "
SETSID=""
command -v setsid >/dev/null 2>&1 && SETSID=setsid
set -f
$SETSID nohup sh -c "${OOM}exec nice -n 10 \"\$@\"" sh "$BINARY" $ARGS > "$R.stdout.log" 2>&1 < /dev/null &
set +f
PID=$!
echo "pid=$PID" >> "$R.launch.txt"
if [ -d /proc/self ]; then
    # A pidfd cannot be redirected to a later process by PID reuse.
    $SETSID nohup python3 -IB -c '
import os, select, signal, sys, time
pid, deadline, exe = sys.argv[1:]
try:
    fd = os.pidfd_open(int(pid))
    while True:
        remaining = int(deadline) - time.time()
        if remaining <= 0:
            if os.path.samefile("/proc/" + pid + "/exe", exe):
                signal.pidfd_send_signal(fd, signal.SIGTERM)
                print("TERM sent")
            break
        if select.select([fd], [], [], min(1, remaining))[0]:
            break
except (ProcessLookupError, FileNotFoundError):
    pass
' "$PID" "$DEADLINE" "$BINARY" > "$R.watchdog.log" 2>&1 < /dev/null &
else
    # Hosts without Linux pidfds retain the portable watchdog.
    nohup sh -c '
        start=$(ps -p "$1" -o lstart=) || exit 0
        while [ "$(date +%s)" -lt "$2" ]; do kill -0 "$1" 2>/dev/null || exit 0; sleep 1; done
        [ "$(ps -p "$1" -o lstart=)" = "$start" ] &&
            ps -p "$1" -o comm= | grep -q moex_twime_cert && kill -TERM "$1"
    ' sh "$PID" "$DEADLINE" > "$R.watchdog.log" 2>&1 < /dev/null &
fi
set +e
wait $PID
CODE=$?
set -e
echo "exit=$CODE at $(msk_time) MSK"
sed -E 's/([Aa]ccount=)"?[^ "]+"?/\1[REDACTED]/g' "$R.stdout.log"
echo "private session evidence in $R"
if [ "$KIND" = order ]; then
    echo "$(date -u +%Y-%m-%dT%H:%M:%SZ) reserved_up_to=$(mark_value "$MARK_FILE") run=$R" >> "$MARK_FILE.ledger"
fi
echo "login occurrences: $(cat "$R"/* "$R.stdout.log" 2>/dev/null | grep -c -F -f "$LOGIN_FILE" || true)"
exit $CODE
