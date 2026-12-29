#!/usr/bin/env python3
# sipsim.py - minimal SIP peers for the tests (Python standard library only)
#
#   sipsim.py registrar PORT CONTROL_FILE [ADDRESS]
#       Answers REGISTER and OPTIONS on ADDRESS (127.0.0.1).  CONTROL_FILE
#       holds the answer to REGISTER: "200" (with Expires: 10), "503",
#       or "drop" (no answer).  Prints one line per REGISTER.
#
#   sipsim.py call TARGET_URI SECONDS OUT.wav [LOCAL_PORT]
#       Calls TARGET_URI (sip:user@127.0.0.1:port), records the received
#       G.711 audio for SECONDS and hangs up.  Writes OUT.wav (8 kHz,
#       16-bit) and OUT.wav.times: per RTP packet, the arrival time
#       (UTC seconds) and the number of samples before it.
#
# Shared by the actsd, actsc and utbd repositories.
#
# Copyright (C) 2026 Gabor Temesi <info@tgabor.eu>
# SPDX-License-Identifier: GPL-3.0-or-later

import os
import random
import socket
import struct
import sys
import time
import wave


def parse(data):
    text = data.decode("utf-8", "replace")
    head = text.split("\r\n\r\n", 1)[0].split("\r\n")
    headers = []
    for line in head[1:]:
        if ":" in line:
            k, v = line.split(":", 1)
            headers.append((k.strip(), v.strip()))
    body = text.split("\r\n\r\n", 1)[1] if "\r\n\r\n" in text else ""
    return head[0], headers, body


def get(headers, name, short=None):
    for k, v in headers:
        if k.lower() == name.lower() or (short and k.lower() == short):
            return v
    return None


def response(start, headers, code, phrase, extra=()):
    out = ["SIP/2.0 %d %s" % (code, phrase)]
    for k, v in headers:
        if k.lower() in ("via", "v", "from", "f", "call-id", "i", "cseq"):
            out.append("%s: %s" % (k, v))
        elif k.lower() in ("to", "t"):
            out.append("%s: %s" % (k, v if ";tag=" in v else v + ";tag=sim%d" % random.randrange(10**6)))
    out += list(extra) + ["Content-Length: 0", "", ""]
    return "\r\n".join(out).encode()


def registrar(port, control, address="127.0.0.1"):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind((address, port))
    print("registrar listening on %d" % port, flush=True)
    while True:
        data, peer = s.recvfrom(65535)
        start, headers, _ = parse(data)
        method = start.split(" ", 1)[0]
        if method == "REGISTER":
            try:
                mode = open(control).read().strip()
            except OSError:
                mode = "200"
            print("%.3f REGISTER -> %s" % (time.time(), mode), flush=True)
            if mode == "200":
                contact = get(headers, "Contact", "m") or ""
                s.sendto(response(start, headers, 200, "OK",
                                  ["Contact: %s;expires=10" % contact.split(";expires")[0],
                                   "Expires: 10"]), peer)
            elif mode == "503":
                s.sendto(response(start, headers, 503, "Service Unavailable"), peer)
        elif method == "OPTIONS":
            s.sendto(response(start, headers, 200, "OK"), peer)


ULAW = []
for i in range(256):
    u = ~i & 0xff
    t = ((u & 0x0f) << 3) + 0x84
    t <<= (u & 0x70) >> 4
    ULAW.append((0x84 - t) if u & 0x80 else (t - 0x84))


def call(target, seconds, out, local_port=5380):
    host, port = target.split("@", 1)[1].split(";")[0].split(":")
    peer = (host, int(port))
    sip = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sip.bind(("127.0.0.1", local_port))
    sip.settimeout(5)
    rtp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    rtp.bind(("127.0.0.1", 0))
    rtp_port = rtp.getsockname()[1]
    tag = "rec%d" % random.randrange(10**6)
    callid = "%d@sipsim" % random.randrange(10**9)

    def request(method, cseq, to, extra=(), body=""):
        branch = "z9hG4bK%d" % random.randrange(10**9)
        lines = ["%s %s SIP/2.0" % (method, target),
                 "Via: SIP/2.0/UDP 127.0.0.1:%d;branch=%s;rport" % (local_port, branch),
                 "Max-Forwards: 70",
                 "From: <sip:recorder@127.0.0.1>;tag=%s" % tag,
                 "To: %s" % to,
                 "Call-ID: %s" % callid,
                 "CSeq: %d %s" % (cseq, method),
                 "Contact: <sip:recorder@127.0.0.1:%d>" % local_port] + list(extra)
        lines += ["Content-Length: %d" % len(body), "", body]
        sip.sendto("\r\n".join(lines).encode(), peer)

    sdp = ("v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=sipsim\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n"
           "m=audio %d RTP/AVP 0\r\na=rtpmap:0 PCMU/8000\r\n" % rtp_port)
    request("INVITE", 1, "<%s>" % target, ["Content-Type: application/sdp"], sdp)
    to = None
    while True:
        start, headers, _ = parse(sip.recv(65535))
        code = int(start.split(" ")[1])
        if code >= 200:
            to = get(headers, "To", "t")
            break
    request("ACK", 1, to)
    if code != 200:
        sys.exit("call failed: %s" % start)

    rtp.settimeout(0.5)
    pcm, times, total = [], [], 0
    end = time.time() + seconds
    while time.time() < end:
        try:
            pkt = rtp.recv(2048)
        except socket.timeout:
            continue
        arrival = time.time()
        payload = pkt[12 + 4 * (pkt[0] & 0x0f):]
        times.append("%.6f %d" % (arrival, total))
        pcm.extend(ULAW[b] for b in payload)
        total += len(payload)
    request("BYE", 2, to)

    with wave.open(out, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(8000)
        w.writeframes(struct.pack("<%dh" % len(pcm), *pcm))
    with open(out + ".times", "w") as f:
        f.write("\n".join(times) + "\n")
    print("recorded %d samples in %d packets" % (total, len(times)))


if __name__ == "__main__":
    if len(sys.argv) >= 4 and sys.argv[1] == "registrar":
        registrar(int(sys.argv[2]), *sys.argv[3:5])
    elif len(sys.argv) >= 5 and sys.argv[1] == "call":
        call(sys.argv[2], float(sys.argv[3]), sys.argv[4],
             int(sys.argv[5]) if len(sys.argv) > 5 else 5380)
    else:
        sys.exit(__doc__ if __doc__ else "see the header of " + os.path.basename(sys.argv[0]))
