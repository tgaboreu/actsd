#!/bin/sh
# call_test.sh - end-to-end test: actsc calls actsd over SIP on loopback
#
#   tests/call_test.sh ACTSD ACTSC
#
# The two programs train a V.22bis link over G.711 RTP, actsc collects
# on-time markers and computes the clock correction (--dry-run: the clock
# is not touched).  Shared by the actsd and actsc repositories.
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
SIP_PORT=5370
HOSTNAME_TEST=pbx.actsd-call-test.example

for d in /var/log/actsd /var/log/actsc; do
    [ -w "$d" ] || { echo "$d is not writable (see the header of $0)" >&2; exit 2; }
done

W=$(mktemp -d)
DPID=
FAILED=0

cleanup() {
    [ -n "$DPID" ] && kill "$DPID" 2>/dev/null && wait "$DPID" 2>/dev/null
    if [ "${CALL_TEST_HOSTS:-0}" = 1 ]; then
        sudo sed -i "/ $HOSTNAME_TEST\$/d" /etc/hosts
    fi
    rm -rf "$W"
}
trap cleanup EXIT INT TERM

ok()   { echo "ok   $1"; }
fail() { echo "FAIL $1"; FAILED=$((FAILED + 1)); }

# start_actsd CONFIG_LINES...: start actsd with these settings
start_actsd() {
    stop_actsd
    printf '%s\n' "local_ip = 127.0.0.1" "sip_port = $SIP_PORT" "$@" > "$W/actsd.conf"
    "$ACTSD" -c "$W/actsd.conf" > "$W/actsd.log" 2>&1 &
    DPID=$!
    i=0
    while ! grep -q "Logs  " "$W/actsd.log" 2>/dev/null; do
        i=$((i + 1))
        if [ $i -gt 50 ] || ! kill -0 "$DPID" 2>/dev/null; then
            echo "actsd did not start:" >&2; cat "$W/actsd.log" >&2; exit 2
        fi
        sleep 0.1
    done
    sleep 0.5
}

stop_actsd() {
    [ -n "$DPID" ] && kill "$DPID" 2>/dev/null && wait "$DPID" 2>/dev/null
    DPID=
}

# call: run actsc once; sets RC and leaves its output in $W/actsc.log
call() {
    printf '%s\n' "mode = sip" "number = sip:time@127.0.0.1:$SIP_PORT" \
        "local_ip = 127.0.0.1" "sip_port = 5372" "dry_run = yes" > "$W/actsc.conf"
    timeout 120 "$ACTSC" -c "$W/actsc.conf" > "$W/actsc.log" 2>&1
    RC=$?
}

show_logs() {
    echo "--- actsc"; tail -n 25 "$W/actsc.log"
    echo "--- actsd"; tail -n 25 "$W/actsd.log"
}

# A successful call: the correction must be small on loopback
expect_sync() {
    call
    step=$(sed -n 's/.*Would step clock by \([-+][0-9]*\)ms.*/\1/p' "$W/actsc.log" | tail -n 1)
    if [ "$RC" -eq 0 ] && [ -n "$step" ] && [ "${step#[-+]}" -lt 500 ]; then
        ok "$1 (correction ${step} ms)"
    else
        fail "$1 (exit $RC, correction '${step}')"; show_logs
    fi
}

expect_rejected() {
    call
    if [ "$RC" -ne 0 ] && grep -q "SIP 403" "$W/actsc.log"; then
        ok "$1"
    else
        fail "$1 (exit $RC)"; show_logs
    fi
}

# 1. Direct call from an allowed address
start_actsd "allow = 127.0.0.1"
expect_sync "direct call: V.22bis link, on-time markers, clock correction"
grep -q "UTC(ACTS)" /var/log/actsd/messages && ok "actsd message log written" \
    || fail "actsd message log written"

# 2. Caller outside the allow list
start_actsd "allow = 192.0.2.1"
expect_rejected "caller outside 'allow' gets 403"

# 3. Registrar that does not resolve at startup: calls are refused, and
#    accepted once the name resolves (without restarting actsd)
if [ "${CALL_TEST_HOSTS:-0}" = 1 ]; then
    start_actsd "registrar = $HOSTNAME_TEST" "username = actsd" "password = test"
    if grep -q "cannot resolve registrar" "$W/actsd.log"; then
        ok "unresolvable registrar is reported"
    else
        fail "unresolvable registrar is reported"; show_logs
    fi
    expect_rejected "registrar unresolved: call refused"
    echo "127.0.0.1 $HOSTNAME_TEST" | sudo tee -a /etc/hosts > /dev/null
    sleep 11                    # actsd retries the lookup every 10 s
    expect_sync "registrar resolves later: call accepted without a restart"
else
    echo "skip registrar resolution test (set CALL_TEST_HOSTS=1)"
fi

stop_actsd
echo
if [ "$FAILED" -eq 0 ]; then echo "all tests passed"; else echo "$FAILED test(s) FAILED"; fi
[ "$FAILED" -eq 0 ]
