#!/bin/sh
# usage: seal.sh <build folder> <seal name> <plan file> <twime_ops.conf>
# Seals one deployment: copies these scripts, the settings, the plan and the plan's order scripts into
# <build>/seal-<name>/ and writes MANIFEST with the commit, the runner's sha256 and every copied file's sha256.
# Runs use only the sealed copies (run.sh in the seal folder), and preflight.sh refuses any difference.
# A seal is never changed: a new plan or new prices need a new seal name.
set -eu
SRC=$(cd "$(dirname "$0")" && pwd)
TWIME_FAIL_PREFIX="SEAL FAIL"
. "$SRC/lib.sh"
[ $# -eq 4 ] || fail "usage: seal.sh <build folder> <seal name> <plan file> <twime_ops.conf>"
BUILD=$(cd "$1" && pwd)
NAME=$2
PLAN=$3
CONF=$4
case "$NAME" in *[!A-Za-z0-9._-]* | "") fail "seal name may use letters, digits, '.', '_' and '-' only" ;; esac
[ -x "$BUILD/moex_twime_cert_runner" ] || fail "no runner in $BUILD"
[ -f "$BUILD/COMMIT" ] || fail "no COMMIT file in $BUILD: seal only builds made from a commit"
COMMIT=$(tr -d '\n' < "$BUILD/COMMIT")
echo "$COMMIT" | grep -Eq '^[0-9a-f]{40}$' || fail "COMMIT is not a full commit SHA"
[ -f "$BUILD/BINARY.sha256" ] || fail "no BINARY.sha256 in $BUILD"
BINARY_SHA=$(sha256_of "$BUILD/moex_twime_cert_runner")
[ "$(cut -d' ' -f1 "$BUILD/BINARY.sha256")" = "$BINARY_SHA" ] || fail "the runner differs from BINARY.sha256"
[ -f "$PLAN" ] || fail "no plan file $PLAN"
[ -f "$CONF" ] || fail "no settings file $CONF"
! grep -q '^# *DRAFT' "$PLAN" || fail "the plan is marked DRAFT; finish it and remove that line first"
S="$BUILD/seal-$NAME"
[ ! -e "$S" ] || fail "$S already exists; use a new seal name"

# Every plan line: order <name> <t0|t1> <order script> <security id> <max qty>
#                  hold  <name> <t0|t1> <hold ms> <keepalive ms>
SCRIPTS=""
NAMES=""
LINES=$(sed 's/#.*//' "$PLAN" | awk 'NF')
[ -n "$LINES" ] || fail "the plan has no entries"
OLDIFS=$IFS
IFS='
'
for line in $LINES; do
    IFS=$OLDIFS
    set -- $line
    kind=$1
    entry=${2:-}
    env=${3:-}
    case "$entry" in *[!A-Za-z0-9_-]* | "") fail "bad entry name in: $line" ;; esac
    case " $NAMES " in *" $entry "*) fail "entry $entry appears twice" ;; esac
    NAMES="$NAMES $entry"
    case "$env" in t0 | t1) ;; *) fail "environment must be t0 or t1 in: $line" ;; esac
    case "$kind" in
        order)
            [ $# -eq 6 ] || fail "an order line has 6 fields: $line"
            case "$4" in order-scripts/*/* | order-scripts/.*) fail "order scripts sit directly in order-scripts/: $line" ;;
                order-scripts/?*) ;; *) fail "order scripts are named order-scripts/<file>: $line" ;; esac
            [ -f "$SRC/$4" ] || fail "no order script $4 under $SRC"
            ! grep -q '^# *DRAFT' "$SRC/$4" || fail "$4 is marked DRAFT; finish it and remove that line first"
            echo "$5" | grep -Eq '^[0-9]+$' || fail "security id must be a number in: $line"
            echo "$6" | grep -Eq '^[0-9]+$' && [ "$6" -ge 1 ] && [ "$6" -le 1000 ] || fail "max qty must be 1..1000 in: $line"
            case " $SCRIPTS " in *" $4 "*) ;; *) SCRIPTS="$SCRIPTS $4" ;; esac
            ;;
        hold)
            [ $# -eq 5 ] || fail "a hold line has 5 fields: $line"
            echo "$4" | grep -Eq '^[0-9]+$' && [ "$4" -ge 1000 ] && [ "$4" -le 3600000 ] || fail "hold ms must be 1000..3600000 in: $line"
            echo "$5" | grep -Eq '^[0-9]+$' && [ "$5" -ge 1000 ] && [ "$5" -le 60000 ] || fail "keepalive ms must be 1000..60000 in: $line"
            ;;
        *) fail "a plan line starts with order or hold: $line" ;;
    esac
    IFS='
'
done
IFS=$OLDIFS

mkdir "$S" "$S/order-scripts"
cp "$SRC/lib.sh" "$SRC/preflight.sh" "$SRC/run.sh" "$S/"
cp "$CONF" "$S/twime_ops.conf"
cp "$PLAN" "$S/plan"
for script in $SCRIPTS; do cp "$SRC/$script" "$S/order-scripts/"; done
chmod 755 "$S/preflight.sh" "$S/run.sh"
{
    echo "commit $COMMIT"
    echo "binary $BINARY_SHA ../moex_twime_cert_runner"
    (cd "$S" && find . -type f ! -name MANIFEST | sed 's#^\./##' | LC_ALL=C sort) | while read -r f; do
        echo "file $(sha256_of "$S/$f") $f"
    done
} > "$S/MANIFEST"
chmod -R a-w "$S"
echo "SEALED $S"
echo "commit $COMMIT"
echo "runner sha256 $BINARY_SHA"
echo "manifest sha256 $(sha256_of "$S/MANIFEST")"
echo "entries:$NAMES"
