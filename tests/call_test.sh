#!/bin/sh
# call_test.sh - end-to-end tests: actsc calls actsd over SIP on loopback
#
#   tests/call_test.sh ACTSD ACTSC
#
# The two programs train a V.22bis link over G.711 RTP, actsc collects
# on-time markers and computes the clock correction (--dry-run: the clock
# is not touched).  On loopback the correct answer is 0.  Also: the
# uncalibrated advance (no echo), simultaneous calls and the call limit,
# the 'allow' list, and recovery of a failed registration (sipsim.py
# plays the registrar).  Shared by the actsd and actsc repositories.
#
# Needs write access to /var/log/actsd and /var/log/actsc, e.g.
#   sudo install -d -o "$USER" /var/log/actsd /var/log/actsc
#
# CALL_TEST_HOSTS=1 also runs the test of a registrar that does not
# resolve at startup; it adds a line to /etc/hosts with sudo (CI only).
#
# Copyright (C) 2026 Gabor Temesi <info@tgabor.eu>
# SPDX-License-Identifier: GPL-3.0-or-later

set -u

ACTSD=$(realpath "$1")
ACTSC=$(realpath "$2")
T=$(dirname "$(realpath "$0")")
SIP_PORT=5370
REG_PORT=5390
HOSTNAME_TEST=pbx.actsd-call-test.example

for d in /var/log/actsd /var/log/actsc; do
    [ -w "$d" ] || { echo "$d is not writable (see the header of $0)" >&2; exit 2; }
done

W=$(mktemp -d)
DPID=
RPID=
FAILED=0

cleanup() {
    [ -n "$DPID" ] && kill "$DPID" 2>/dev/null && wait "$DPID" 2>/dev/null
    [ -n "$RPID" ] && kill "$RPID" 2>/dev/null && wait "$RPID" 2>/dev/null
    if [ "${CALL_TEST_HOSTS:-0}" = 1 ]; then
        sudo sed -i "/ $HOSTNAME_TEST\$/d" /etc/hosts
    fi
    rm -rf "$W"
}
trap cleanup EXIT INT TERM

ok()   { echo "ok   $1"; }
fail() { echo "FAIL $1"; FAILED=$((FAILED + 1)); }

# wait_for FILE PATTERN SECONDS
wait_for() {
    i=0
    while ! grep -q "$2" "$1" 2>/dev/null; do
        i=$((i + 1))
        [ $i -gt $(($3 * 10)) ] && return 1
        sleep 0.1
    done
}

# start_actsd CONFIG_LINES...: start actsd with these settings
start_actsd() {
    stop_actsd
    printf '%s\n' "local_ip = 127.0.0.1" "sip_port = $SIP_PORT" "$@" > "$W/actsd.conf"
    "$ACTSD" -c "$W/actsd.conf" > "$W/actsd.log" 2>&1 &
    DPID=$!
    wait_for "$W/actsd.log" "Logs  " 5 || { echo "actsd did not start:" >&2; cat "$W/actsd.log" >&2; exit 2; }
    sleep 0.5
}

stop_actsd() {
    [ -n "$DPID" ] && kill "$DPID" 2>/dev/null && wait "$DPID" 2>/dev/null
    [ -n "$DPID" ] && cat "$W/actsd.log" >> "$W/actsd.all"     # earlier runs
    DPID=
}

# call NAME PORT [CONFIG_LINES...]: run actsc once with this SIP port,
# output in $W/NAME.log, exit code in $W/NAME.rc
call() {
    name=$1; port=$2; shift 2
    printf '%s\n' "mode = sip" "number = sip:time@127.0.0.1:$SIP_PORT" \
        "local_ip = 127.0.0.1" "sip_port = $port" "dry_run = yes" "$@" > "$W/$name.conf"
    timeout 120 "$ACTSC" -c "$W/$name.conf" > "$W/$name.log" 2>&1
    echo $? > "$W/$name.rc"
}

show_logs() {
    echo "--- actsc"; tail -n 25 "$W/$1.log"
    echo "--- actsd"; tail -n 25 "$W/actsd.log"
}

# expect_sync NAME MIN_MS MAX_MS LABEL: the call succeeded, correction in range
expect_sync() {
    rc=$(cat "$W/$1.rc")
    step=$(sed -n 's/.*Would step clock by \([-+][0-9.]*\)ms.*/\1/p' "$W/$1.log" | tail -n 1)
    if [ "$rc" -eq 0 ] && [ -n "$step" ] &&
       awk -v s="$step" -v a="$2" -v b="$3" 'BEGIN { exit !(s >= a && s <= b) }'; then
        ok "$4 (correction ${step} ms)"
    else
        fail "$4 (exit $rc, correction '${step}', expected $2..$3 ms)"; show_logs "$1"
    fi
}

# expect_rejected NAME CODE LABEL
expect_rejected() {
    rc=$(cat "$W/$1.rc")
    if [ "$rc" -ne 0 ] && grep -q "SIP $2" "$W/$1.log"; then
        ok "$3"
    else
        fail "$3 (exit $rc)"; show_logs "$1"
    fi
}

# 1. Direct call with echo: calibrated ('#'), the correction is ~0
start_actsd "allow = 127.0.0.1"
call direct 5372 "username = caller4711"
expect_sync direct -5 5 "calibrated call: V.22bis link, '#' markers, correction near 0"
grep -q "marker='#'" "$W/direct.log" && ok "actsc used calibrated markers" \
    || fail "actsc used calibrated markers"
grep -q "UTC(ACTS) #" /var/log/actsd/messages && ok "actsd message log written" \
    || fail "actsd message log written"

# 2. Without echo the advance stays at 50 ms.  On loopback the marker
#    leaves 50 ms early and the two modems delay it by about 17 ms, so
#    the correction is about +33 ms: the error calibration removes
call noecho 5372 "echo = no"
expect_sync noecho 25 45 "uncalibrated call (echo = no): fixed 50 ms advance"

# 3. Two calls at once; with max_calls = 1 the second is busy
call para1 5374 & P1=$!
sleep 1
call para2 5376
wait $P1
expect_sync para1 -5 5 "two calls at once: first"
expect_sync para2 -5 5 "two calls at once: second"

start_actsd "allow = 127.0.0.1" "max_calls = 1"
call busy1 5378 & P1=$!
sleep 2
call busy2 5380 "username = busy4711"
wait $P1
expect_rejected busy2 486 "max_calls = 1: second caller gets 486 Busy"

# 4. Caller outside the allow list
start_actsd "allow = 192.0.2.1"
call denied 5372
expect_rejected denied 403 "caller outside 'allow' gets 403"

# Caller IDs and addresses: in the connections file, not on stdout
# (the journal); the other logs name the call by number
CONN=/var/log/actsd/connections
if grep -q "incoming call: from=<caller4711> via 127.0.0.1" $CONN &&
   grep -q "Rejected call from <busy4711> via 127.0.0.1: 486" $CONN &&
   grep -q "Rejected call from 127.0.0.1: 403 unauthorised source" $CONN; then
    ok "connections file has the callers, refused ones too"
else
    fail "connections file has the callers"; tail -n 20 $CONN
fi
cat "$W/actsd.all" "$W/actsd.log" > "$W/stdout"
if ! grep -q "4711\|via 127.0.0.1" "$W/stdout" && grep -q "#1 === Incoming call (" "$W/stdout"; then
    ok "stdout names calls by number, without caller IDs"
else
    fail "stdout without caller IDs"; grep -n "4711\|via 127\|Incoming" "$W/stdout"
fi

# 5. Registration: a failed refresh is retried until the registrar is back
echo 200 > "$W/registrar"
python3 -u "$T/sipsim.py" registrar $REG_PORT "$W/registrar" > "$W/registrar.log" 2>&1 &
RPID=$!
sleep 1
start_actsd "registrar = 127.0.0.1:$REG_PORT" "username = actsd" "password = test"
if wait_for "$W/actsd.log" "Registered with" 5; then
    echo 503 > "$W/registrar"           # the refresh (Expires: 10) fails
    if wait_for "$W/actsd.log" "retry in" 15; then
        echo 200 > "$W/registrar"
        i=0
        while [ "$(grep -c "Registered with" "$W/actsd.log")" -lt 2 ] && [ $i -lt 300 ]; do
            i=$((i + 1)); sleep 0.1
        done
        if [ "$(grep -c "Registered with" "$W/actsd.log")" -ge 2 ]; then
            ok "failed registration refresh is retried and recovers"
        else
            fail "failed registration refresh is retried and recovers"; tail -n 20 "$W/actsd.log"
        fi
    else
        fail "failed registration refresh is retried (no retry)"; tail -n 20 "$W/actsd.log"
    fi
else
    fail "registers with the registrar"; tail -n 20 "$W/actsd.log"
fi
kill "$RPID" 2>/dev/null; wait "$RPID" 2>/dev/null; RPID=

# 6. Registrar that does not resolve at startup: calls are refused, and
#    accepted once the name resolves (without restarting actsd)
if [ "${CALL_TEST_HOSTS:-0}" = 1 ]; then
    start_actsd "registrar = $HOSTNAME_TEST" "username = actsd" "password = test"
    if grep -q "cannot resolve registrar" "$W/actsd.log"; then
        ok "unresolvable registrar is reported"
    else
        fail "unresolvable registrar is reported"; tail -n 20 "$W/actsd.log"
    fi
    call unresolved 5372
    expect_rejected unresolved 403 "registrar unresolved: call refused"
    echo "127.0.0.1 $HOSTNAME_TEST" | sudo tee -a /etc/hosts > /dev/null
    sleep 11                    # actsd retries the lookup every 10 s
    call resolved 5372
    expect_sync resolved -5 5 "registrar resolves later: call accepted without a restart"
else
    echo "skip registrar resolution test (set CALL_TEST_HOSTS=1)"
fi

stop_actsd
echo
if [ "$FAILED" -eq 0 ]; then echo "all tests passed"; else echo "$FAILED test(s) FAILED"; fi
[ "$FAILED" -eq 0 ]
