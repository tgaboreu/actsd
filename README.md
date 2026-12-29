# actsd — Automated Computer Time Service (ACTS) Daemon

A V.22bis 2400bps software modem that provides NIST-compatible
ACTS time signals over SIP/VoIP.  It works with any SIP PBX or
provider (Asterisk, FreeSWITCH, hosted PBXs, SIP trunks), or
takes calls directly.

**Service:** [time.tgabor.eu](https://time.tgabor.eu)  
**Contact:** `info@tgabor.eu`  
**Version:** 2.2.1

---

## How It Works

```
Physical modem ─── PSTN/VoIP ─── SIP PBX / provider ─── SIP + RTP ─── actsd
                                                                        │
                                                                  spandsp V.22bis
                                                                  software modem
                                                                        │
                                                                  UTC time signals
```

actsd registers with a SIP PBX or provider as a SIP user, answers
incoming calls, performs a V.22bis 2400bps handshake via spandsp
over G.711 (A-law or µ-law) RTP, and transmits NIST-format UTC time
messages once per second.  Up to `max_calls` callers (4 by default)
are served at once; each call has its own modem.

The on-time marker leaves exactly msADV before the second it marks:
the modem runs sample by sample and holds the line idle until then,
to one V.22bis symbol (1.7 ms).  msADV starts at 50 ms.  A caller
that echoes the marker back (actsc does) gets a calibrated advance:
actsd measures the round trip, sets msADV to half of it and, once
three round trips agree, sends `#` instead of `*` as the marker, as
the NIST service does.  Over loopback the calibrated result is within
about 1 ms; uncalibrated it is off by the path delay.

A call ends when the caller drops its carrier, when the line
carries noise or call-progress tones instead of a modem signal
(detected from framing errors), or after the 40 second service
time.  Every call is also capped by a watchdog, so a call can
never keep the daemon busy.

The RTP media path is deliberately bare: no jitter buffer, packet
loss concealment, silence suppression or echo cancellation, all of
which corrupt modem signals.  Lost packets are passed to the modem
as gaps so it keeps its timing.

---

## Time Message Format

```
                                 D  L
  MJD    YR MO DA H  M  S     ST S DUT1  msADV          <OTM>
 61277 26-08-25 07:56:44       50 0 +.0 050.0 UTC(ACTS) *
```

| Field | Description |
|-------|-------------|
| MJD | Modified Julian Day number |
| YR-MO-DA | UTC date |
| H:M:S | UTC time (one second ahead — valid on receipt of `*`) |
| DST | `00` = standard time, `50` = DST in effect (European rules) |
| LS | Leap second flag: `0` = none, `1` = add, `2` = drop |
| DUT1 | UT1 − UTC in 0.1s steps |
| msADV | On-time marker advance (ms): 50.0, or half the measured round trip |
| `*` | On-time marker — time is valid at the moment of receipt |
| `#` | On-time marker, advance calibrated from the caller's echo |

### Commands (sent from the remote terminal)

| Character | Action |
|-----------|--------|
| `?` | Display help menu |
| `%` | Disconnect at next on-time marker |
| `*` or `#` | Echo of the on-time marker: calibrates msADV |

Maximum connection time: 40 seconds.

---

## Dependencies

Both are standard distribution packages:

| Library | Debian / Ubuntu | Fedora / RHEL | Purpose |
|---------|-----------------|---------------|---------|
| spandsp | `libspandsp-dev` | `spandsp-devel` | V.22bis software modem, G.711 |
| Sofia-SIP | `libsofia-sip-ua-dev` | `sofia-sip-devel` | SIP signalling |

```bash
apt install build-essential pkg-config libspandsp-dev libsofia-sip-ua-dev   # Debian / Ubuntu
dnf install gcc make pkgconf spandsp-devel sofia-sip-devel                     # Fedora
pacman -S base-devel spandsp sofia-sip                                         # Arch
```

You also need either a SIP PBX or provider that routes calls to
actsd, or a caller that can send SIP directly (see
[Direct SIP](#direct-sip-without-a-pbx)).

---

## Building

```bash
make
```

The Makefile finds the libraries with pkg-config and checks the
headers first.  For a library installed outside the system paths:

```bash
make PKG_CONFIG_PATH=/opt/sofia-sip/lib/pkgconfig
```

`sip.c` / `sip.h` hold the SIP user agent and RTP code.  They are
shared with actsc and utbd, and identical in all three projects.

### Testing

```bash
sudo install -d -o "$USER" /var/log/actsd /var/log/actsc
make check ACTSC=../actsc/actsc
```

`tests/call_test.sh` runs an end-to-end call between actsd and actsc
on loopback: a V.22bis link, on-time markers and the clock correction
(actsc runs with `--dry-run`), and the `allow` list.  It needs the
other program's binary (ACTSC) and write access to both log directories.
The GitHub Actions workflow runs it on every push and pull request; it
also checks that `sip.c` / `sip.h` are identical in all three projects.

---

## Installation

### Install binary and configuration

```bash
make install
```

This will:

- Install the binary to `/usr/local/sbin/actsd`
- Create `/etc/actsd/` and install `actsd.conf` from the sample
- Create `/var/log/actsd/`
- Install logrotate configuration to `/etc/logrotate.d/actsd`

If `/etc/actsd/actsd.conf` already exists it will not be
overwritten. The sample will be placed alongside it as
`actsd.conf.sample` for reference.

### Install binary, configuration, and systemd service

```bash
make install-service
```

This runs `make install` and additionally:

- Installs `/etc/systemd/system/actsd.service`
- Runs `systemctl daemon-reload`

---

## Configuration

### Configuration file

The default configuration file is `/etc/actsd/actsd.conf`
(`key = value`, `#` comments).

```ini
registrar = pbx.example.com
username  = actsd
password  = changeme
```

| Key | Default | Meaning |
|-----|---------|---------|
| `registrar` | — | SIP PBX or provider to register with, `host[:port]`; a failed registration is retried (10 s, doubling to 5 min) |
| `username` | — | SIP user (required with a registrar) |
| `password` | — | SIP password (digest authentication) |
| `allow` | the registrar | Who may call in: `any`, or a comma-separated list of IPv4 addresses / CIDR networks |
| `sip_port` | 5060 | Local SIP port (UDP) |
| `rtp_ports` | 10000-10099 | RTP media port range (UDP) |
| `local_ip` | automatic | Local address for SIP and RTP (default: the one that routes to the registrar; followed if it changes, e.g. when the network comes up late at boot) |
| `public_ip` | — | Address advertised in SIP and SDP behind NAT |
| `max_calls` | 4 | Calls served at the same time (1–16) |
| `dut1` | 0 | UT1 − UTC in tenths of a second (−9..9), from IERS Bulletin A |

Either `registrar` or `allow` must be set.  Unknown keys produce a
warning; settings from actsd 1.x stop it with an error (see
[Upgrading from 1.x](#upgrading-from-1x)).

### Command-line options

Command-line options override the configuration file.

```
Usage: actsd [OPTIONS]

Options:
  -r, --registrar=HOST   SIP PBX or provider to register with
  -u, --username=USER    SIP user name
  -w, --password=PASS    SIP password
  -a, --allow=LIST       Addresses allowed to call: 'any' or
                         IPs / CIDRs (default: the registrar)
  -p, --sip-port=PORT    Local SIP port (default: 5060)
  -c, --config=FILE      Configuration file
                         (default: /etc/actsd/actsd.conf)
  -h, --help             Display help and exit
  -V, --version          Display version information and exit
```

---

## Connecting to a PBX

actsd behaves like a SIP phone: it registers, and the PBX routes a
number to it.  Use G.711 only (A-law or µ-law) end to end — modem
signals do not survive compressed codecs — and keep the PBX from
adding a jitter buffer or transcoding on this call.

### Asterisk (PJSIP)

```ini
; pjsip.conf — needs a UDP transport, e.g. [transport-udp]
[actsd]
type=endpoint
context=from-internal
disallow=all
allow=alaw,ulaw
auth=actsd-auth
aors=actsd

[actsd-auth]
type=auth
auth_type=userpass
username=actsd
password=changeme

[actsd]
type=aor
max_contacts=1
qualify_frequency=60

; extensions.conf — the number callers dial
exten => 1235,1,Dial(PJSIP/actsd)
```

### Other PBXs and providers

Create a SIP extension or account with a user name and password,
allow only G.711, and point a number at it.  On FreeSWITCH that is a
directory user with `absolute_codec_string=PCMA,PCMU` on the call;
on a hosted PBX or SIP trunk, register actsd with the account
details the provider gives you (`registrar = sip.provider.example`).

### Direct SIP (without a PBX)

Without a registrar, actsd accepts calls from the addresses in
`allow`:

```ini
allow = 192.0.2.0/24
```

A caller then dials `sip:anything@<actsd address>:5060`, for
example actsc with `number = sip:time@192.0.2.5`.

---

## Firewall and NAT

Open from the PBX / provider address:

- `sip_port` (default 5060/udp)
- `rtp_ports` (default 10000–10099/udp)

Behind NAT with the PBX outside, forward those ports to actsd and
set `public_ip` to the external address.  On Asterisk, set
`rtp_symmetric=yes`, `force_rport=yes` and `rewrite_contact=yes` on
the endpoint.

## Security

- Calls are accepted only from `allow` (by default, the registrar's
  addresses); others get `403 Forbidden`.  If the registrar's name does
  not resolve at startup, calls are refused and the lookup is retried
  every 10 seconds.  Only G.711 audio is accepted.
- RTP is accepted only from the address negotiated in SDP.
- Caller ID is reduced to printable ASCII of bounded length before
  it is logged.
- At most `max_calls` calls (others get `486 Busy Here`), each capped
  by a watchdog; the only caller input acted upon is `?`, `%` and the
  echoed marker.  What a caller sends is logged once per second, not
  per character.
- The systemd unit runs actsd as an unprivileged user with no
  capabilities, a system-call filter and a read-only file system.
  `IPAddressAllow=` in the unit can restrict traffic to the PBX.

---

## Running

### As a systemd service (recommended)

```bash
nano /etc/actsd/actsd.conf
systemctl enable --now actsd
systemctl status actsd
journalctl -fu actsd
```

### Standalone

```bash
# Default config file
actsd

# Custom config file
actsd --config /etc/actsd/actsd-test.conf

# No config file
actsd --registrar pbx.example.com --username actsd --password mysecret
```

---

## Logging

actsd writes to four log destinations simultaneously:

| Destination | Contents | Command |
|-------------|----------|---------|
| stdout | All events (standalone use) | — |
| systemd journal | All events with `[CATEGORY]` prefix, without caller IDs | `journalctl -fu actsd` |
| `/var/log/actsd/registration` | SIP registration events | `tail -f /var/log/actsd/registration` |
| `/var/log/actsd/connections` | Handshake and connection details, caller IDs | `tail -f /var/log/actsd/connections` |
| `/var/log/actsd/messages` | TX/RX messages per call | `tail -f /var/log/actsd/messages` |

All log file entries are timestamped in UTC:

```
/var/log/actsd/registration
────────────────────────────────────────────────────────────
[2026-10-25 07:55:00 UTC] actsd 2.2.1 starting: registrar=pbx.example.com username=actsd
[2026-10-25 07:55:00 UTC] Registered with pbx.example.com as actsd

/var/log/actsd/connections
────────────────────────────────────────────────────────────
[2026-10-25 07:56:42 UTC] #1 incoming call: from=John Doe <+36201234567> via 192.0.2.10
[2026-10-25 07:56:42 UTC] Call answered: starting V.22bis handshake timeout=45s
[2026-10-25 07:56:43 UTC] Carrier up: event=#1 elapsed=1s state=HANDSHAKE
[2026-10-25 07:56:44 UTC] V.22bis training succeeded: 2400 bps after 2s
[2026-10-25 07:56:49 UTC] Data link established: 2400 bps (settle=5000ms)
[2026-10-25 07:57:05 UTC] Call ended (remote hangup): duration=23s sent=1150 recv=1149 consumed=1270 bytes

/var/log/actsd/messages
────────────────────────────────────────────────────────────
[2026-10-25 07:56:42 UTC] #1 --- BEGIN CALL ---
[2026-10-25 07:56:52 UTC] TX: 61338 26-10-25 07:56:53 00 0 +.0 050.0 UTC(ACTS) *
[2026-10-25 07:56:53 UTC] TX: 61338 26-10-25 07:56:54 00 0 +.0 050.0 UTC(ACTS) *
[2026-10-25 07:57:05 UTC] --- END CALL (remote hangup, duration=23s) ---
```

Logs are rotated weekly, compressed, and deleted after 12 weeks
(`/etc/logrotate.d/actsd`).  actsd reopens its log files on SIGHUP.

### Personal data

Caller IDs (display name and number) and the address a call came from
are personal data.  actsd writes them only to
`/var/log/actsd/connections`, including refused calls; stdout, syslog
and so the journal name a call by its number (`#1`), which the
connections file resolves.  Their retention is therefore the 12 weeks
of `/etc/logrotate.d/actsd` and does not depend on the journal's.  If
you back up `/var/log`, keep those backups no longer, or leave
`/var/log/actsd` out.  To find a caller's entries (an access or erasure
request):

```
sudo zgrep -h '+36201234567' /var/log/actsd/connections*
```

Under systemd, `systemctl status actsd` shows the registration and
call counts, and the unit's watchdog restarts actsd if its main loop
ever stops.  Once an hour actsd logs the same status line.

---

## Upgrading from 1.x

actsd 1.x used IAX2 through libiax2; 2.x uses SIP.  Replace the
settings and the PBX side:

| 1.x (IAX2) | 2.x (SIP) |
|------------|-----------|
| `host` + `port` | `registrar = host[:port]` (SIP port, usually 5060) |
| `peername` | `username` |
| `secret` | `password` |
| — | `allow`, `sip_port`, `rtp_ports`, `local_ip`, `public_ip` (optional) |

On Asterisk, replace the `iax.conf` peer with a PJSIP endpoint (see
[Connecting to a PBX](#connecting-to-a-pbx)) and change the
dialplan from `Dial(IAX2/actsd)` to `Dial(PJSIP/actsd)`.  libiax2
and the iaxmodem source tree are no longer needed.

---

## Uninstalling

```bash
make uninstall
```

This stops and disables the service, removes the binary,
systemd unit, and logrotate configuration.  Configuration
(`/etc/actsd/`) and logs (`/var/log/actsd/`) are preserved:

```bash
rm -rf /etc/actsd /var/log/actsd
```

---

## File Layout

```
/usr/local/sbin/actsd              Binary
/etc/actsd/actsd.conf              Configuration file
/etc/actsd/actsd.conf.sample       Annotated sample (after upgrade)
/etc/systemd/system/actsd.service  Systemd unit
/etc/logrotate.d/actsd             Log rotation configuration
/var/log/actsd/registration        SIP registration log
/var/log/actsd/connections         Connection and handshake log
/var/log/actsd/messages            TX/RX message log
```

---

## License

Copyright (C) 2026 Gabor Temesi <info@tgabor.eu>

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or (at
your option) any later version.

This program is distributed in the hope that it will be useful, but
WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
General Public License for more details.

The full license text is in [COPYING](COPYING).
`SPDX-License-Identifier: GPL-3.0-or-later`

### Third-party components

The program is linked with these libraries; no third-party source
code is included in this repository.

| Component | License | Project |
|-----------|---------|---------|
| spandsp | LGPL-2.1-only (library) | https://github.com/freeswitch/spandsp |
| Sofia-SIP | LGPL-2.1-or-later | https://github.com/freeswitch/sofia-sip |

Both libraries may be used by GPL-3.0 programs.  Distribution packages
of Sofia-SIP may link OpenSSL 3 (Apache-2.0), which is compatible with
GPL-3.0 as well.

**Note for binary distributors.**  Besides its LGPL-2.1 code, the
spandsp library contains a few files licensed GPL-2.0-only
(`image_translate.c` in 0.0.6; also `sprt.c` and `v150_1*.c` in newer
snapshots).  GPL-2.0-only and GPL-3.0 code cannot be combined in one
work.  This program does not use those parts, and none of this affects
building it from source or running it.  If you distribute *binaries*,
link spandsp statically (the linker then includes only the LGPL-2.1
modem objects that are used, and the LGPL-2.1 relinking terms apply)
or use a spandsp build without the GPL-2.0-only files.
