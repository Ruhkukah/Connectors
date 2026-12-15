# Shared helpers for the TWIME operator scripts. Sourced, not run. POSIX sh (dash on the host).

fail() {
    echo "${TWIME_FAIL_PREFIX:-FAIL}: $1"
    exit 1
}

sha256_of() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | cut -d' ' -f1
    else
        shasum -a 256 "$1" | cut -d' ' -f1
    fi
}

file_mode() {
    stat -c %a "$1" 2>/dev/null || stat -f %Lp "$1"
}

# Last-modified time in epoch seconds.
file_mtime() {
    stat -c %Y "$1" 2>/dev/null || stat -f %m "$1"
}

resolve_ipv4() {
    if command -v getent >/dev/null 2>&1; then
        getent ahostsv4 "$1" | head -1 | cut -d' ' -f1
    else
        python3 -I -c 'import socket, sys; print(socket.gethostbyname(sys.argv[1]))' "$1" 2>/dev/null
    fi
}

msk_time() {
    if [ -n "${1:-}" ]; then
        TZ=Europe/Moscow date -d "@$1" +%H:%M:%S 2>/dev/null || TZ=Europe/Moscow date -r "$1" +%H:%M:%S
    else
        TZ=Europe/Moscow date +%H:%M:%S
    fi
}

# Loads twime_ops.conf from the seal folder and checks every setting is there.
load_conf() {
    [ -f "$1/twime_ops.conf" ] || fail "no twime_ops.conf in $1"
    # shellcheck disable=SC1091
    . "$1/twime_ops.conf"
    for key in WORK_DIR LOGIN_FILE MARK_FILE ACCOUNT RUNS_DIR T0_NAME T0_IP T0_PORT T1_NAME T1_IP T1_PORT CHECK_NTP \
        FORBIDDEN_IPS; do
        eval "value=\${$key:-}"
        [ -n "$value" ] || fail "twime_ops.conf has no $key"
    done
}

# Sets EP_NAME, EP_IP, EP_PORT for t0 or t1.
endpoint_for() {
    case "$1" in
        t0) EP_NAME=$T0_NAME; EP_IP=$T0_IP; EP_PORT=$T0_PORT ;;
        t1) EP_NAME=$T1_NAME; EP_IP=$T1_IP; EP_PORT=$T1_PORT ;;
        *) fail "environment must be t0 or t1, not '$1'" ;;
    esac
    for forbidden in $FORBIDDEN_IPS; do
        [ "$EP_IP" != "$forbidden" ] || fail "$EP_IP is a production address"
    done
}

# Prints the plan line for an entry name, or nothing.
plan_line() {
    sed 's/#.*//' "$1/plan" | awk -v name="$2" 'NF && $2 == name { print; exit }'
}

# The mark file's reserved_up_to value, or nothing.
mark_value() {
    sed -n 's/^reserved_up_to=\([0-9][0-9]*\)$/\1/p' "$1" | head -1
}
