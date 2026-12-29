#!/bin/sh
# boot_test.sh - the daemon registers whatever happens while a VM boots
#
#   tests/boot_test.sh DAEMON
#
#  - The network comes up after the daemon started: the SIP socket must
#    move from 127.0.0.1 to the new address (network namespaces; needs
#    root, sudo without a password, or unprivileged user namespaces).
#  - NTP sets the clock back by an hour: a failed registration must be
#    retried, and a good one refreshed, on time (needs libfaketime).
#
# A part that cannot run is skipped, or fails with BOOT_TEST=1 (CI).
# Shared by the actsd and utbd repositories.
#
# Copyright (C) 2026 Gabor Temesi <info@tgabor.eu>
# SPDX-License-Identifier: GPL-3.0-or-later

set -u
T=$(dirname "$(realpath "$0")")
DAEMON=$(realpath "$1")
PORT=5391

# registered FILE COUNT SECONDS: wait for COUNT REGISTERs answered with 200
registered() {
    i=0
    while [ "$(grep -c -- '-> 200' "$1" 2>/dev/null)" -lt "$2" ]; do
        i=$((i + 1))
        [ $i -gt $(($3 * 10)) ] && return 1
        sleep 0.1
    done
}

config() {      # config REGISTRAR [LINES...]
    printf 'registrar = %s\n' "$1"; shift
    printf '%s\n' "username = test" "password = test" "sip_port = 5377" "$@"
}

# Runs in its own network namespace, as root there
if [ "${2:-}" = netns ]; then
    W=$3
    ip link set lo up
    unshare -n sleep 120 & PEER=$!
    sleep 0.5
    config "10.9.0.1:$PORT" > "$W/net.conf"
    "$DAEMON" -c "$W/net.conf" > "$W/net.log" 2>&1 & D=$!
    sleep 3
    ip link add v0 type veth peer name v1
    ip link set v1 netns $PEER
    nsenter -t $PEER -n sh -c "ip link set lo up; ip addr add 10.9.0.1/24 dev v1; ip link set v1 up"
    nsenter -t $PEER -n python3 -u "$T/sipsim.py" registrar $PORT "$W/ok" 10.9.0.1 > "$W/net.reg" 2>&1 & R=$!
    sleep 1
    ip addr add 10.9.0.2/24 dev v0
    ip link set v0 up
    registered "$W/net.reg" 2 40; rc=$?         # the first and a refresh
    kill $D $R $PEER
    chmod -R a+rX "$W"
    exit $rc
fi

W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
echo 200 > "$W/ok"
FAILED=0
ok()   { echo "ok   $1"; }
fail() { echo "FAIL $1"; FAILED=$((FAILED + 1)); }
skip() { if [ "${BOOT_TEST:-0}" = 1 ]; then fail "$1 (cannot run)"; else echo "skip $1"; fi; }

LABEL="network up 4 s after the start: registers from the new address"
if unshare -rn true 2>/dev/null; then NS="unshare -rn"
elif sudo -n unshare -n true 2>/dev/null; then NS="sudo -n unshare -n"
else NS=; fi
if [ -z "$NS" ]; then
    skip "$LABEL"
elif $NS sh "$0" "$DAEMON" netns "$W"; then
    ok "$LABEL"
else
    fail "$LABEL"; grep -i "regist\|address\|network" "$W/net.log"; cat "$W/net.reg"
fi

LIB=
for f in /usr/lib64/libfaketime.so.1 /usr/lib64/faketime/libfaketime.so.1 \
         /usr/lib/*/faketime/libfaketime.so.1; do
    [ -e "$f" ] && LIB=$f
done

# clock_back FIRST_ANSWER COUNT LABEL
clock_back() {
    [ -n "$LIB" ] || { skip "$3"; return; }
    config "127.0.0.1:$PORT" "local_ip = 127.0.0.1" > "$W/clock.conf"
    echo "$1" > "$W/answer"; echo "+0" > "$W/time"; : > "$W/clock.reg"
    python3 -u "$T/sipsim.py" registrar $PORT "$W/answer" > "$W/clock.reg" 2>&1 & R=$!
    sleep 1
    LD_PRELOAD=$LIB FAKETIME_TIMESTAMP_FILE=$W/time FAKETIME_NO_CACHE=1 \
        FAKETIME_DONT_FAKE_MONOTONIC=1 DONT_FAKE_MONOTONIC=1 \
        "$DAEMON" -c "$W/clock.conf" > "$W/clock.log" 2>&1 & D=$!
    sleep 3
    echo "-3600" > "$W/time"; echo 200 > "$W/answer"
    if registered "$W/clock.reg" "$2" 30; then ok "$3"
    else fail "$3"; grep -i "regist" "$W/clock.log"; cat "$W/clock.reg"; fi
    kill $D; wait $D 2>/dev/null
    kill $R; wait $R 2>/dev/null
}
clock_back 503 1 "clock set back 1 h after a failed registration: retried on time"
clock_back 200 3 "clock set back 1 h while registered: refreshed on time"

echo
if [ $FAILED -eq 0 ]; then echo "boot tests passed"; else echo "$FAILED boot test(s) FAILED"; fi
[ $FAILED -eq 0 ]
