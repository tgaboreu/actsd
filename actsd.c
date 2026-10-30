/*
 * actsd.c - V.22bis Software Modem / NIST ACTS Time Service Daemon
 *
 * A SIP user agent that answers incoming calls with a spandsp V.22bis
 * 2400bps modem and transmits NIST-format UTC time codes once per
 * second.  It registers with a SIP PBX or provider, or takes calls
 * directly from allowed addresses.  See sip.c for SIP and RTP.
 *
 *   - Configuration is loaded from /etc/actsd/actsd.conf by default.
 *     A custom path can be specified with --config.
 *     CLI arguments always override config file values.
 *     Run 'actsd --help' for full usage.
 *
 *   - Three dedicated log files (reopened on SIGHUP):
 *       /var/log/actsd/registration  - SIP registration events
 *       /var/log/actsd/connections   - Handshake and connection details
 *       /var/log/actsd/messages      - TX/RX messages per call
 *
 * Call lifecycle:
 *
 *   IDLE -> HANDSHAKE -> SETTLING -> CONNECTED -> DRAINING -> SILENCE
 *        -> HANGUP -> IDLE
 *
 *   Audio is transmitted on a fixed 20ms clock for the whole call,
 *   independent of received audio.  Every state except IDLE is bounded
 *   by MAX_CALL_SEC, so a call can never block the daemon.
 *
 * On-time marker:
 *
 *   At the start of second N the time code for second N+1 is queued
 *   without its trailing '*'.  The '*' is released OTM_ADVANCE_MS
 *   before second N+1, the advance announced in the msADV field.
 *
 * Copyright (C) 2026 Gabor Temesi <info@tgabor.eu>
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <math.h>
#include <getopt.h>
#include <limits.h>
#include <sys/time.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <syslog.h>

#include <spandsp.h>

#include "sip.h"

/* ------------------------------------------------------------------ */
/*  Version                                                             */
/* ------------------------------------------------------------------ */
#define ACTSD_VERSION           "2.0.0"

/* ------------------------------------------------------------------ */
/*  Configuration defaults                                              */
/* ------------------------------------------------------------------ */
#define DEFAULT_CONFIG_FILE     "/etc/actsd/actsd.conf"
#define DEFAULT_SIP_PORT        5060
#define DEFAULT_RTP_MIN         10000
#define DEFAULT_RTP_MAX         10099

/* ------------------------------------------------------------------ */
/*  Log file paths                                                      */
/* ------------------------------------------------------------------ */
#define LOG_DIR                 "/var/log/actsd"
#define LOG_PATH_REGISTRATION   LOG_DIR "/registration"
#define LOG_PATH_CONNECTIONS    LOG_DIR "/connections"
#define LOG_PATH_MESSAGES       LOG_DIR "/messages"

/* ------------------------------------------------------------------ */
/*  Modem / call parameters                                             */
/* ------------------------------------------------------------------ */
#define FRAME_SAMPLES           160
#define FRAME_MS                20
#define CALL_DURATION_SEC       40
#define HANDSHAKE_TIMEOUT_SEC   45

/* Hard upper bound for a call in any state */
#define MAX_CALL_SEC            (HANDSHAKE_TIMEOUT_SEC + CALL_DURATION_SEC + 15)

/* The on-time marker is sent this early to compensate for path delay */
#define OTM_ADVANCE_MS          50

/*
 * Framing errors per second that mean the V.22bis signal is gone.
 * A clean link has none; demodulated noise or call progress tones
 * (e.g. busy tone after the remote modem hung up) produce dozens.
 */
#define LINE_LOST_FRAMING_ERRORS 5

#define TRAINING_SETTLE_FRAMES      250
#define POST_DRAIN_MARK_FRAMES      150
#define CARRIER_DROP_SILENCE_FRAMES 150

/* ------------------------------------------------------------------ */
/*  Async framing                                                       */
/* ------------------------------------------------------------------ */
#define ASYNC_BITS_PER_CHAR     10
#define ASYNC_START_BIT         0
#define ASYNC_STOP_BIT          1
#define ASYNC_BIT_IDLE          -1
#define ASYNC_BIT_DATA_LSB       1
#define ASYNC_BIT_DATA_MSB       8
#define ASYNC_BIT_STOP           9

/* ------------------------------------------------------------------ */
/*  RX deframing state                                                  */
/* ------------------------------------------------------------------ */
typedef enum {
    RX_STATE_IDLE,
    RX_STATE_DATA,
    RX_STATE_STOP
} rx_state_t;

/* ------------------------------------------------------------------ */
/*  Diagnostic                                                          */
/* ------------------------------------------------------------------ */
#define AUDIO_FRAME_LOG_INTERVAL  500

/* ------------------------------------------------------------------ */
/*  State machine                                                       */
/* ------------------------------------------------------------------ */
typedef enum {
    STATE_IDLE,
    STATE_HANDSHAKE,
    STATE_SETTLING,
    STATE_CONNECTED,
    STATE_DRAINING,
    STATE_SILENCE,
    STATE_HANGUP
} call_state_t;

static const char *state_name[] = {
    "IDLE", "HANDSHAKE", "SETTLING", "CONNECTED",
    "DRAINING", "SILENCE", "HANGUP"
};

/* ------------------------------------------------------------------ */
/*  Configuration structure                                             */
/* ------------------------------------------------------------------ */
typedef struct {
    char registrar[256];        /* SIP PBX / provider, host[:port] */
    char username[64];
    char password[64];
    char allow[256];            /* who may call in, see sip.h */
    char local_ip[64];
    char public_ip[64];
    int  sip_port;
    int  rtp_min, rtp_max;
    char config_file[PATH_MAX];
    int  config_file_required;  /* 1 if set explicitly via --config */
} actsd_config_t;

/* File-scope so event handlers can reference it without parameters */
static actsd_config_t g_cfg;

/* ------------------------------------------------------------------ */
/*  Global state                                                        */
/* ------------------------------------------------------------------ */
typedef struct {
    sip_call_t          *call;
    call_state_t         state;
    time_t               call_start;
    time_t               last_second;

    v22bis_state_t      *modem;
    int                  modem_rate;
    int                  carrier_count;
    int                  retrain_count;

    /* TX queue */
    uint8_t              tx_bytes[8192];
    int                  tx_len;
    int                  tx_byte_pos;
    int                  tx_bit_pos;
    unsigned long        tx_bytes_consumed;

    /* Pending on-time marker */
    int                  otm_pending;
    time_t               otm_second;

    /* RX deframing */
    rx_state_t           rx_char_state;
    int                  rx_char_bits;
    int                  rx_char_bit_count;
    int                  framing_errors;    /* in the current second */

    int                  disconnect_requested;

    int                  settle_frames_remaining;
    int                  drain_mark_frames_remaining;
    int                  silence_frames_remaining;

    struct timespec      next_tx;

    unsigned long        frames_sent;
    unsigned long        frames_recv;

    int                  running;
} actsd_t;

static actsd_t g;

/* ------------------------------------------------------------------ */
/*  Log file handles                                                    */
/* ------------------------------------------------------------------ */
static FILE *log_f_reg  = NULL;
static FILE *log_f_conn = NULL;
static FILE *log_f_msg  = NULL;

/* Set by SIGHUP handler — checked in main loop */
static volatile sig_atomic_t g_reopen_logs_flag = 0;

/* ------------------------------------------------------------------ */
/*  Logging                                                             */
/*                                                                      */
/*  LOG()         - general: stdout (the journal under systemd)        */
/*  LOG_REG()     - SIP registration: file + syslog                   */
/*  LOG_CONN()    - connection / handshake: file + syslog              */
/*  LOG_MSG()     - TX/RX messages: file + syslog                      */
/* ------------------------------------------------------------------ */

#define LOG(fmt, ...) \
do { \
    time_t _t = time(NULL); \
    struct tm *_tm = gmtime(&_t); \
    fprintf(stdout, "[%04d-%02d-%02d %02d:%02d:%02dZ] " fmt "\n", \
            _tm->tm_year+1900, _tm->tm_mon+1, _tm->tm_mday, \
            _tm->tm_hour, _tm->tm_min, _tm->tm_sec, ##__VA_ARGS__); \
    fflush(stdout); \
} while(0)

/* Write to a dedicated log file with timestamp, and to syslog */
static void log_write(FILE *f, int prio,
                      const char *category, const char *fmt, ...)
{
    va_list ap;
    char    msg[1024];
    char    ts[32];
    time_t  now = time(NULL);
    struct tm *tm = gmtime(&now);

    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S UTC", tm);

    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    if (f) {
        fprintf(f, "[%s] %s\n", ts, msg);
        fflush(f);
    }

    syslog(prio, "[%s] %s", category, msg);
}

#define LOG_REG(prio, ...)  log_write(log_f_reg,  prio, "REGISTRATION", __VA_ARGS__)
#define LOG_CONN(prio, ...) log_write(log_f_conn, prio, "CONNECTION",   __VA_ARGS__)
#define LOG_MSG(prio, ...)  log_write(log_f_msg,  prio, "MESSAGE",      __VA_ARGS__)

/* ------------------------------------------------------------------ */
/*  Log file management                                                 */
/* ------------------------------------------------------------------ */
static int logs_open(void)
{
    if (mkdir(LOG_DIR, 0750) < 0 && errno != EEXIST) {
        fprintf(stderr, "ERROR: Cannot create log directory %s: %s\n",
                LOG_DIR, strerror(errno));
        return -1;
    }

    log_f_reg  = fopen(LOG_PATH_REGISTRATION, "a");
    log_f_conn = fopen(LOG_PATH_CONNECTIONS,  "a");
    log_f_msg  = fopen(LOG_PATH_MESSAGES,     "a");

    if (!log_f_reg || !log_f_conn || !log_f_msg) {
        fprintf(stderr, "ERROR: Cannot open log files in %s: %s\n",
                LOG_DIR, strerror(errno));
        return -1;
    }

    return 0;
}

static void logs_close(void)
{
    if (log_f_reg)  { fclose(log_f_reg);  log_f_reg  = NULL; }
    if (log_f_conn) { fclose(log_f_conn); log_f_conn = NULL; }
    if (log_f_msg)  { fclose(log_f_msg);  log_f_msg  = NULL; }
}

static void logs_reopen(void)
{
    logs_close();
    logs_open();
    LOG("Log files reopened (SIGHUP)");
}

/* ------------------------------------------------------------------ */
/*  Config file parser                                                  */
/*  key = value format, # for comments                                 */
/*  CLI values already present in cfg are NOT overwritten.             */
/* ------------------------------------------------------------------ */
static int config_parse(actsd_config_t *cfg)
{
    FILE *f = fopen(cfg->config_file, "r");
    if (!f) {
        if (cfg->config_file_required) {
            fprintf(stderr, "ERROR: Cannot open config file %s: %s\n",
                    cfg->config_file, strerror(errno));
            return -1;
        }
        return 0;  /* Default config file absent — not an error */
    }

    char line[256];
    int  lineno = 0;

    while (fgets(line, sizeof(line), f)) {
        lineno++;

        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';

        /* Skip leading whitespace, blank lines, comments */
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\0') continue;

        char *eq = strchr(p, '=');
        if (!eq) {
            fprintf(stderr, "WARNING: %s:%d: malformed line: %s\n",
                    cfg->config_file, lineno, line);
            continue;
        }

        /* Key */
        char key[64] = {0};
        *eq = '\0';
        char *kend = eq - 1;
        while (kend > p && (*kend == ' ' || *kend == '\t')) kend--;
        snprintf(key, sizeof(key), "%.*s", (int)(kend - p + 1), p);

        /* Value */
        char val[256] = {0};
        char *vp = eq + 1;
        while (*vp == ' ' || *vp == '\t') vp++;
        char *vend = vp + strlen(vp) - 1;
        while (vend > vp &&
            (*vend == ' ' || *vend == '\t' || *vend == '\r'))
            vend--;
        if (vp <= vend)
            snprintf(val, sizeof(val), "%.*s", (int)(vend - vp + 1), vp);

        /*
         * Only set value from config if not already set via CLI.
         * snprintf throughout — always null-terminates.
         */
        if (strcmp(key, "registrar") == 0) {
            if (cfg->registrar[0] == '\0')
                snprintf(cfg->registrar, sizeof(cfg->registrar), "%s", val);
        } else if (strcmp(key, "username") == 0) {
            if (cfg->username[0] == '\0')
                snprintf(cfg->username, sizeof(cfg->username), "%s", val);
        } else if (strcmp(key, "password") == 0) {
            if (cfg->password[0] == '\0')
                snprintf(cfg->password, sizeof(cfg->password), "%s", val);
        } else if (strcmp(key, "allow") == 0) {
            if (cfg->allow[0] == '\0')
                snprintf(cfg->allow, sizeof(cfg->allow), "%s", val);
        } else if (strcmp(key, "local_ip") == 0) {
            if (cfg->local_ip[0] == '\0')
                snprintf(cfg->local_ip, sizeof(cfg->local_ip), "%s", val);
        } else if (strcmp(key, "public_ip") == 0) {
            if (cfg->public_ip[0] == '\0')
                snprintf(cfg->public_ip, sizeof(cfg->public_ip), "%s", val);
        } else if (strcmp(key, "sip_port") == 0) {
            if (cfg->sip_port == 0)
                cfg->sip_port = atoi(val);
        } else if (strcmp(key, "rtp_ports") == 0) {
            if (cfg->rtp_min == 0 &&
                sscanf(val, "%d-%d", &cfg->rtp_min, &cfg->rtp_max) != 2)
                fprintf(stderr, "WARNING: %s:%d: rtp_ports must be MIN-MAX\n",
                        cfg->config_file, lineno);
        } else if (!strcmp(key, "host") || !strcmp(key, "port") ||
                   !strcmp(key, "peername") || !strcmp(key, "secret")) {
            fprintf(stderr, "ERROR: %s:%d: '%s' is an IAX2 setting; actsd 2.x "
                    "uses SIP (see README.md, 'Upgrading from 1.x')\n",
                    cfg->config_file, lineno, key);
            fclose(f);
            return -1;
        } else {
            fprintf(stderr, "WARNING: %s:%d: unknown key: %s\n",
                    cfg->config_file, lineno, key);
        }
    }

    fclose(f);
    return 0;
}

/* ------------------------------------------------------------------ */
/*  Config validation                                                   */
/* ------------------------------------------------------------------ */
static int config_validate(const actsd_config_t *cfg)
{
    int ok = 1;
    if (!cfg->registrar[0] && !cfg->allow[0]) {
        fprintf(stderr, "ERROR: set 'registrar' (register with a PBX) and/or "
                        "'allow' (accept calls from these addresses).\n");
        ok = 0;
    }
    if (cfg->registrar[0] && !cfg->username[0]) {
        fprintf(stderr, "ERROR: 'username' is required with a registrar.\n");
        ok = 0;
    }
    if (cfg->sip_port <= 0 || cfg->sip_port > 65535) {
        fprintf(stderr, "ERROR: 'sip_port' must be 1..65535.\n");
        ok = 0;
    }
    if (cfg->rtp_min < 1024 || cfg->rtp_max > 65535 || cfg->rtp_max <= cfg->rtp_min) {
        fprintf(stderr, "ERROR: 'rtp_ports' must be a range within 1024-65535.\n");
        ok = 0;
    }
    return ok ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/*  Help and version                                                    */
/* ------------------------------------------------------------------ */
static void print_help(const char *prog)
{
    printf(
        "Usage: %s [OPTIONS]\n"
        "\n"
        "ACTS Time Service Daemon — V.22bis 2400bps modem over SIP/VoIP\n"
        "Answers SIP calls with NIST-format UTC time signals.\n"
        "\n"
        "Options:\n"
        "  -r, --registrar=HOST   SIP PBX or provider to register with\n"
        "  -u, --username=USER    SIP user name\n"
        "  -w, --password=PASS    SIP password\n"
        "  -a, --allow=LIST       Addresses allowed to call: 'any' or\n"
        "                         IPs / CIDRs (default: the registrar)\n"
        "  -p, --sip-port=PORT    Local SIP port (default: %d)\n"
        "  -c, --config=FILE      Configuration file\n"
        "                         (default: %s)\n"
        "  -h, --help             Display this help and exit\n"
        "  -V, --version          Display version information and exit\n"
        "\n"
        "Configuration:\n"
        "  Options may be set in a configuration file (key = value format).\n"
        "  Command-line arguments always override configuration file values.\n"
        "  If no configuration file is found and no CLI options are given,\n"
        "  actsd will refuse to start.\n"
        "\n"
        "Log files:\n"
        "  %-40s SIP registration events\n"
        "  %-40s Handshake and connection details\n"
        "  %-40s TX/RX messages per call\n"
        "\n"
        "All events are also written to the system journal.\n"
        "  journalctl -fu actsd\n"
        "\n"
        "Examples:\n"
        "  # Run with default config file\n"
        "  %s\n"
        "\n"
        "  # Run with custom config file\n"
        "  %s --config /etc/actsd/actsd-test.conf\n"
        "\n"
        "  # Run fully standalone (no config file)\n"
        "  %s --registrar pbx.example.com \\\n"
        "  %*s--username actsd --password mysecret\n"
        "\n"
        "Service:\n"
        "  time.tgabor.eu — https://time.tgabor.eu\n"
        "\n",
        prog,
        DEFAULT_SIP_PORT,
        DEFAULT_CONFIG_FILE,
        LOG_PATH_REGISTRATION,
        LOG_PATH_CONNECTIONS,
        LOG_PATH_MESSAGES,
        prog, prog, prog,
        (int)strlen(prog) + 1, ""
    );
}

static void print_version(void)
{
    printf(
        "actsd %s\n"
        "Copyright (C) 2026 Gabor Temesi <info@tgabor.eu>\n"
        "License GPLv3+: GNU GPL version 3 or later <https://gnu.org/licenses/gpl.html>\n"
        "This is free software: you are free to change and redistribute it.\n"
        "There is NO WARRANTY, to the extent permitted by law.\n"
        "\n"
        "Libraries:\n"
        "  spandsp    (LGPL-2.1)          https://github.com/freeswitch/spandsp\n"
        "  Sofia-SIP  (LGPL-2.1-or-later) https://github.com/freeswitch/sofia-sip\n",
        ACTSD_VERSION
    );
}

/* ------------------------------------------------------------------ */
/*  CLI parser                                                          */
/* ------------------------------------------------------------------ */
static int cli_parse(int argc, char *argv[], actsd_config_t *cfg)
{
    static const struct option long_opts[] = {
        { "registrar", required_argument, NULL, 'r' },
        { "username",  required_argument, NULL, 'u' },
        { "password",  required_argument, NULL, 'w' },
        { "allow",     required_argument, NULL, 'a' },
        { "sip-port",  required_argument, NULL, 'p' },
        { "config",   required_argument, NULL, 'c' },
        { "help",     no_argument,       NULL, 'h' },
        { "version",  no_argument,       NULL, 'V' },
        { NULL, 0, NULL, 0 }
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "r:u:w:a:p:c:hV",
                              long_opts, NULL)) != -1) {
        switch (opt) {
            case 'r':
                snprintf(cfg->registrar, sizeof(cfg->registrar), "%s", optarg);
                break;
            case 'u':
                snprintf(cfg->username, sizeof(cfg->username), "%s", optarg);
                break;
            case 'w':
                snprintf(cfg->password, sizeof(cfg->password), "%s", optarg);
                break;
            case 'a':
                snprintf(cfg->allow, sizeof(cfg->allow), "%s", optarg);
                break;
            case 'p':
                cfg->sip_port = atoi(optarg);
                break;
            case 'c':
                snprintf(cfg->config_file, sizeof(cfg->config_file), "%s", optarg);
                cfg->config_file_required = 1;
                break;
            case 'h':
                print_help(argv[0]);
                exit(EXIT_SUCCESS);
            case 'V':
                print_version();
                exit(EXIT_SUCCESS);
            default:
                fprintf(stderr, "Try '%s --help' for more information.\n", argv[0]);
                return -1;
        }
    }

    if (optind < argc) {
        fprintf(stderr, "ERROR: Unexpected argument: %s\n", argv[optind]);
        fprintf(stderr, "Try '%s --help' for more information.\n", argv[0]);
        return -1;
    }

    return 0;
}

/* ------------------------------------------------------------------ */
/*  Timing helpers                                                      */
/* ------------------------------------------------------------------ */
static void ts_now(struct timespec *ts)
{
    clock_gettime(CLOCK_MONOTONIC, ts);
}

static void ts_add_ms(struct timespec *ts, long ms)
{
    ts->tv_nsec += ms * 1000000L;
    while (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec++;
        ts->tv_nsec -= 1000000000L;
    }
}

static long ms_until(const struct timespec *deadline)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (deadline->tv_sec  - now.tv_sec)  * 1000L
         + (deadline->tv_nsec - now.tv_nsec) / 1000000L;
}

/* ------------------------------------------------------------------ */
/*  DST indicator (European rules)                                      */
/* ------------------------------------------------------------------ */
static int dst_indicator(struct tm *utc)
{
    int y = utc->tm_year + 1900;
    int m = utc->tm_mon + 1;
    int d = utc->tm_mday;

    if (m < 3 || m > 10) return 0;
    if (m > 3 && m < 10) return 50;

    struct tm probe;
    memset(&probe, 0, sizeof(probe));

    if (m == 3) {
        probe.tm_year = y - 1900;
        probe.tm_mon  = 2;
        probe.tm_mday = 31;
        mktime(&probe);
        int last_sun = 31 - probe.tm_wday;
        if (d < last_sun) return 0;
        if (d > last_sun) return 50;
        return (utc->tm_hour >= 1) ? 50 : 0;
    }

    probe.tm_year = y - 1900;
    probe.tm_mon  = 9;
    probe.tm_mday = 31;
    mktime(&probe);
    int last_sun = 31 - probe.tm_wday;
    if (d < last_sun) return 50;
    if (d > last_sun) return 0;
    return (utc->tm_hour < 1) ? 50 : 0;
}

/* ------------------------------------------------------------------ */
/*  ACTS time code for second t, without the on-time marker            */
/* ------------------------------------------------------------------ */
static void build_acts_string(char *buf, size_t buflen, time_t t)
{
    struct tm *utc = gmtime(&t);
    long mjd       = (long)(t / 86400) + 40587;   /* 1970-01-01 = MJD 40587 */

    snprintf(buf, buflen,
             "%05ld %02d-%02d-%02d %02d:%02d:%02d %02d 0 +.0 %03d.0 UTC(ACTS) ",
             mjd,
             utc->tm_year % 100,
             utc->tm_mon + 1,
             utc->tm_mday,
             utc->tm_hour,
             utc->tm_min,
             utc->tm_sec,
             dst_indicator(utc),
             OTM_ADVANCE_MS);
}

/* ------------------------------------------------------------------ */
/*  Banner                                                              */
/* ------------------------------------------------------------------ */
static const char ACTS_BANNER[] =
    "\r\n"
    "          AUTOMATED COMPUTER TIME SERVICE (ACTS)\r\n"
    "          time.tgabor.eu -- V.22bis 2400bps\r\n"
    "\r\n"
    " Format:\r\n"
    "                                 D  L\r\n"
    "   MJD    YR MO DA H  M  S     ST S DUT1  msADV          <OTM>\r\n"
    " 47999 90-04-18 21:39:17        50 0 +.1 050.0 UTC(ACTS) *\r\n"
    "\r\n"
    " Commands:  ? = help     % = disconnect at next on-time marker\r\n"
    " Max connection time: 40 seconds\r\n"
    "\r\n";

/* ------------------------------------------------------------------ */
/*  Help menu                                                           */
/* ------------------------------------------------------------------ */
static const char ACTS_HELP[] =
    "\r\n"
    "                         DESCRIPTION OF THE\r\n"
    "                AUTOMATED COMPUTER TIME SERVICE (ACTS)\r\n"
    "                time.tgabor.eu -- V.22bis 2400bps\r\n"
    "\r\n"
    "The service uses a V.22bis 2400bps software modem.  All messages\r\n"
    "are sent using standard ASCII characters, 8 bits, no parity, 1\r\n"
    "stop bit (8N1).\r\n"
    "\r\n"
    "Format of the time message:\r\n"
    "\r\n"
    "                                   D  L\r\n"
    "  MJD    YR MO DA H  M  S        ST S DUT1  msADV         <OTM>\r\n"
    " 47999 90-04-18 21:39:17         50 0 +.1 050.0 UTC(ACTS) *\r\n"
    "\r\n"
    "The message transmits Universal Coordinated Time (UTC).\r\n"
    "\r\n"
    "MJD: Modified Julian Day number.  Advances by 1 at 0000 UTC.\r\n"
    "\r\n"
    "DST: Daylight Saving Time indicator (European rules):\r\n"
    "  00 = Standard time\r\n"
    "  50 = DST (summer time) in effect\r\n"
    "\r\n"
    "LS: Leap second flag:\r\n"
    "  0 = No leap second event pending\r\n"
    "  1 = Leap second to be added as 23:59:60 UTC on last day\r\n"
    "      of current month\r\n"
    "  2 = Leap second to be dropped; 23:59:58 UTC is followed\r\n"
    "      by 00:00:00 UTC of the next day\r\n"
    "\r\n"
    "DUT1: Approximate difference between earth rotation time (UT1)\r\n"
    "      and UTC in steps of 0.1 second.  DUT1 = UT1 - UTC\r\n"
    "\r\n"
    "msADV: Milliseconds the on-time marker (*) is transmitted early\r\n"
    "       to compensate for modem and telephone network delay.\r\n"
    "       The (*) is valid when received.\r\n"
    "\r\n"
    "Commands:\r\n"
    "  ? - Display this help message\r\n"
    "  % - Request disconnect at the next on-time marker\r\n"
    "\r\n"
    "Maximum connection time: 40 seconds.\r\n"
    "\r\n"
    "For more information:\r\n"
    "  email: info@tgabor.eu\r\n"
    "  web:   https://time.tgabor.eu\r\n"
    "\r\n";

/* ------------------------------------------------------------------ */
/*  TX queue                                                            */
/*                                                                      */
/*  tx_bytes[tx_byte_pos] is the byte being sent (if tx_bit_pos is     */
/*  not idle) or the next one to send.                                  */
/* ------------------------------------------------------------------ */
static int tx_queued(void)
{
    return g.tx_len - g.tx_byte_pos;
}

static void tx_enqueue(const char *data, int len)
{
    if (g.tx_byte_pos > 0) {
        memmove(g.tx_bytes, g.tx_bytes + g.tx_byte_pos, tx_queued());
        g.tx_len     -= g.tx_byte_pos;
        g.tx_byte_pos = 0;
    }
    if (g.tx_len + len > (int)sizeof(g.tx_bytes)) {
        LOG("WARN: TX queue full (%d free), dropping %d bytes",
            (int)sizeof(g.tx_bytes) - g.tx_len, len);
        return;
    }
    memcpy(g.tx_bytes + g.tx_len, data, len);
    g.tx_len += len;
}

static void tx_puts(const char *s)
{
    tx_enqueue(s, (int)strlen(s));
}

/* Discard queued bytes that have not started transmitting */
static void tx_drop_pending(void)
{
    g.tx_len = g.tx_byte_pos + (g.tx_bit_pos != ASYNC_BIT_IDLE ? 1 : 0);
}

static void tx_clear(void)
{
    g.tx_len      = 0;
    g.tx_byte_pos = 0;
    g.tx_bit_pos  = ASYNC_BIT_IDLE;
    g.otm_pending = 0;
}

/* ------------------------------------------------------------------ */
/*  modem_get_bit() - async 8N1 TX framing                             */
/* ------------------------------------------------------------------ */
static int modem_get_bit(void *user_data)
{
    (void)user_data;

    if (g.tx_bit_pos == ASYNC_BIT_IDLE) {
        if (g.tx_byte_pos >= g.tx_len)
            return 1;
        g.tx_bit_pos = ASYNC_BIT_DATA_LSB;
        return ASYNC_START_BIT;
    }

    if (g.tx_bit_pos <= ASYNC_BIT_DATA_MSB) {
        int bit = (g.tx_bytes[g.tx_byte_pos] >> (g.tx_bit_pos - 1)) & 1;
        g.tx_bit_pos++;
        return bit;
    }

    /* ASYNC_BIT_STOP */
    g.tx_byte_pos++;
    g.tx_bit_pos = ASYNC_BIT_IDLE;
    g.tx_bytes_consumed++;
    return ASYNC_STOP_BIT;
}

/* ------------------------------------------------------------------ */
/*  on_rx_char() - handle a fully received async 8N1 character         */
/* ------------------------------------------------------------------ */
static void on_rx_char(uint8_t c)
{
    /* Only the connected phase carries meaningful data from the caller */
    if (g.state != STATE_CONNECTED) return;

    LOG("RX char: 0x%02x '%c'",
        c, (c >= 0x20 && c < 0x7f) ? (char)c : '.');

    if (c >= 0x20 && c < 0x7f)
        LOG_MSG(LOG_INFO, "RX: %c", (char)c);

    switch (c) {
        case '?':
            /* Ignore repeats while a help text is already queued */
            if (tx_queued() > (int)sizeof(ACTS_HELP)) break;
            LOG("Help request ('?') - enqueuing help menu (%d bytes)",
                (int)(sizeof(ACTS_HELP) - 1));
            tx_puts(ACTS_HELP);
            break;

        case '%':
            if (!g.disconnect_requested) {
                LOG("Disconnect request ('%%') - will disconnect at "
                    "next on-time marker");
                g.disconnect_requested = 1;
            }
            break;

        default:
            break;
    }
}

/* ------------------------------------------------------------------ */
/*  modem_put_bit() - async 8N1 RX deframing + status events           */
/* ------------------------------------------------------------------ */
static void modem_put_bit(void *user_data, int bit)
{
    (void)user_data;
    long elapsed = (long)(time(NULL) - g.call_start);

    if (bit < 0) {
        switch (bit) {

            case SIG_STATUS_CARRIER_UP:
                g.carrier_count++;
                LOG("V.22bis: CARRIER UP (event #%d, elapsed=%lds, state=%s)",
                    g.carrier_count, elapsed, state_name[g.state]);
                LOG_CONN(LOG_INFO,
                         "Carrier up: event=#%d elapsed=%lds state=%s",
                         g.carrier_count, elapsed, state_name[g.state]);
                break;

            case SIG_STATUS_TRAINING_SUCCEEDED:
                /* Reported by the TX side once it starts pulling data bits */
                if (g.state != STATE_HANDSHAKE) break;
                LOG("V.22bis: TRAINING SUCCEEDED at %d bps after %lds - "
                    "settling for %dms",
                    g.modem_rate, elapsed, TRAINING_SETTLE_FRAMES * FRAME_MS);
                LOG_CONN(LOG_NOTICE,
                         "V.22bis training succeeded: %d bps after %lds",
                         g.modem_rate, elapsed);
                g.state                   = STATE_SETTLING;
                g.settle_frames_remaining = TRAINING_SETTLE_FRAMES;
                break;

            case SIG_STATUS_TRAINING_FAILED:
                LOG("V.22bis: TRAINING FAILED (elapsed=%lds)", elapsed);
                LOG_CONN(LOG_WARNING,
                         "V.22bis training failed: elapsed=%lds", elapsed);
                break;

            case SIG_STATUS_CARRIER_DOWN:
                /* spandsp restarts the whole modem (RX and TX) here */
                if (g.state == STATE_HANDSHAKE || g.state == STATE_SETTLING) {
                    LOG("V.22bis: CARRIER DOWN during %s - retraining "
                        "(elapsed=%lds)", state_name[g.state], elapsed);
                    LOG_CONN(LOG_INFO,
                             "Carrier down during %s - retraining elapsed=%lds",
                             state_name[g.state], elapsed);
                    g.state = STATE_HANDSHAKE;
                } else if (g.state != STATE_IDLE && g.state != STATE_HANGUP) {
                    LOG("V.22bis: CARRIER DOWN in %s - hanging up",
                        state_name[g.state]);
                    LOG_CONN(LOG_NOTICE, "Carrier down: state=%s - hanging up",
                             state_name[g.state]);
                    g.state = STATE_HANGUP;
                }
                break;

            case SIG_STATUS_MODEM_RETRAIN_OCCURRED:
                g.retrain_count++;
                LOG("V.22bis: RETRAIN #%d (elapsed=%lds)",
                    g.retrain_count, elapsed);
                LOG_CONN(LOG_WARNING,
                         "V.22bis retrain #%d: elapsed=%lds",
                         g.retrain_count, elapsed);
                tx_clear();
                g.state         = STATE_HANDSHAKE;
                g.rx_char_state = RX_STATE_IDLE;
                break;

            default:
                break;
        }
        return;
    }

    switch (g.rx_char_state) {

        case RX_STATE_IDLE:
            if (bit == 0) {
                g.rx_char_state     = RX_STATE_DATA;
                g.rx_char_bits      = 0;
                g.rx_char_bit_count = 0;
            }
            break;

        case RX_STATE_DATA:
            g.rx_char_bits |= (bit & 1) << g.rx_char_bit_count;
            g.rx_char_bit_count++;
            if (g.rx_char_bit_count == 8)
                g.rx_char_state = RX_STATE_STOP;
            break;

        case RX_STATE_STOP:
            if (bit == 1)
                on_rx_char((uint8_t)g.rx_char_bits);
            else
                g.framing_errors++;
            g.rx_char_state = RX_STATE_IDLE;
            break;
    }
}

/* ------------------------------------------------------------------ */
/*  Audio                                                               */
/* ------------------------------------------------------------------ */
static int call_active(void)
{
    return g.state != STATE_IDLE && g.state != STATE_HANGUP;
}

static void process_rx_audio(const int16_t *pcm, int n)
{
    if (g.frames_recv > 0 && g.frames_recv % AUDIO_FRAME_LOG_INTERVAL == 0) {
        int32_t peak = 0;
        int64_t sum  = 0;
        for (int i = 0; i < n; i++) {
            int32_t s = abs(pcm[i]);
            if (s > peak) peak = s;
            sum += (int64_t)pcm[i] * pcm[i];
        }
        double rms_dbfs = 10.0 * log10((double)sum / n / (32768.0 * 32768.0)
                                       + 1e-30);
        LOG("rx_level: peak=%d rms=%.1f dBFS recv=%lu sent=%lu "
            "state=%s queue=%d",
            peak, rms_dbfs, g.frames_recv, g.frames_sent,
            state_name[g.state], tx_queued());
    }

    v22bis_rx(g.modem, (int16_t *)pcm, n);
}

static void send_audio_frame(void)
{
    int16_t pcm[FRAME_SAMPLES];

    memset(pcm, 0, sizeof(pcm));
    if (g.state != STATE_SILENCE)
        v22bis_tx(g.modem, pcm, FRAME_SAMPLES);

    sip_send_audio(g.call, pcm, FRAME_SAMPLES);
    g.frames_sent++;
}

/* ------------------------------------------------------------------ */
/*  tx_tick() - runs every FRAME_MS while a call is active             */
/* ------------------------------------------------------------------ */
static void tx_tick(void)
{
    if (g.state == STATE_SETTLING && --g.settle_frames_remaining <= 0) {
        LOG_CONN(LOG_NOTICE,
                 "Data link established: %d bps (settle=%dms)",
                 g.modem_rate, TRAINING_SETTLE_FRAMES * FRAME_MS);
        tx_clear();
        tx_puts(ACTS_BANNER);
        g.state       = STATE_CONNECTED;
        g.last_second = time(NULL);
        LOG("=== Data link ESTABLISHED at %d bps, banner %d bytes ===",
            g.modem_rate, tx_queued());
    }

    /*
     * Release the on-time marker so that it starts within half a frame
     * of OTM_ADVANCE_MS before the second it belongs to.  If anything
     * else is still queued (e.g. help text) the marker would be late,
     * so the line is closed without it.
     */
    if (g.otm_pending) {
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        long ms_to_otm = (long)(g.otm_second - now.tv_sec) * 1000L
                       - now.tv_nsec / 1000000L;
        if (ms_to_otm <= OTM_ADVANCE_MS + FRAME_MS / 2) {
            tx_puts(tx_queued() == 0 ? "*\r\n" : "\r\n");
            g.otm_pending = 0;
        }
    }

    if (g.state == STATE_DRAINING && tx_queued() == 0) {
        if (g.drain_mark_frames_remaining == 0) {
            g.drain_mark_frames_remaining = POST_DRAIN_MARK_FRAMES;
            LOG("Queue drained - %d frames (%dms) MARK to flush pipeline",
                POST_DRAIN_MARK_FRAMES, POST_DRAIN_MARK_FRAMES * FRAME_MS);
        }
        if (--g.drain_mark_frames_remaining <= 0) {
            g.state                    = STATE_SILENCE;
            g.silence_frames_remaining = CARRIER_DROP_SILENCE_FRAMES;
            LOG("MARK complete - silence until CARRIER_DOWN "
                "(safety timeout %dms)",
                CARRIER_DROP_SILENCE_FRAMES * FRAME_MS);
        }
    }

    if (g.state == STATE_SILENCE && --g.silence_frames_remaining <= 0) {
        LOG("WARN: Silence safety timeout (%dms) - "
            "CARRIER_DOWN never received - hanging up anyway",
            CARRIER_DROP_SILENCE_FRAMES * FRAME_MS);
        LOG_CONN(LOG_WARNING,
                 "Silence safety timeout (%dms) - forcing hangup",
                 CARRIER_DROP_SILENCE_FRAMES * FRAME_MS);
        g.state = STATE_HANGUP;
        return;
    }

    send_audio_frame();
}

/* ------------------------------------------------------------------ */
/*  Per-second logic                                                    */
/* ------------------------------------------------------------------ */
static void start_goodbye(const char *msg)
{
    tx_drop_pending();
    g.otm_pending                 = 0;
    tx_puts(msg);
    g.state                       = STATE_DRAINING;
    g.drain_mark_frames_remaining = 0;
}

static void check_per_second(void)
{
    if (!call_active()) return;

    time_t now     = time(NULL);
    long   elapsed = (long)(now - g.call_start);

    if (now == g.last_second) return;
    g.last_second = now;

    if (elapsed >= MAX_CALL_SEC) {
        LOG("Call watchdog: still in %s after %lds - hanging up",
            state_name[g.state], elapsed);
        LOG_CONN(LOG_WARNING, "Call watchdog: state=%s after %lds",
                 state_name[g.state], elapsed);
        g.state = STATE_HANGUP;
        return;
    }

    int framing_errors = g.framing_errors;
    g.framing_errors   = 0;
    if (framing_errors >= LINE_LOST_FRAMING_ERRORS &&
        g.state != STATE_HANDSHAKE && g.state != STATE_SETTLING) {
        LOG("Line lost: %d framing errors/s in %s - hanging up",
            framing_errors, state_name[g.state]);
        LOG_CONN(LOG_NOTICE,
                 "Line lost: %d framing errors/s state=%s - hanging up",
                 framing_errors, state_name[g.state]);
        g.state = STATE_HANGUP;
        return;
    }

    switch (g.state) {

        case STATE_HANDSHAKE:
        case STATE_SETTLING:
            LOG("Handshake/settle: elapsed=%lds carrier=%d "
                "settle_remaining=%d tx=%lu rx=%lu",
                elapsed, g.carrier_count, g.settle_frames_remaining,
                g.frames_sent, g.frames_recv);
            if (elapsed >= HANDSHAKE_TIMEOUT_SEC) {
                LOG("Handshake TIMEOUT after %lds", elapsed);
                LOG_CONN(LOG_WARNING,
                         "V.22bis handshake timeout after %lds", elapsed);
                g.state = STATE_HANGUP;
            }
            break;

        case STATE_CONNECTED: {
            if (g.disconnect_requested) {
                LOG("Disconnect requested by remote ('%%')");
                start_goodbye("\r\nDisconnect requested. Goodbye.\r\n");
                break;
            }

            if (elapsed >= CALL_DURATION_SEC) {
                LOG("Service time limit (%ds) reached", CALL_DURATION_SEC);
                start_goodbye("\r\nService time limit reached. Goodbye.\r\n");
                break;
            }

            /* Banner or help still going out: skip this second's code */
            if (tx_queued() > 0 || g.otm_pending) {
                LOG("TX[%02lds] busy (%d bytes queued) - no time code",
                    elapsed, tx_queued());
                break;
            }

            char acts[128];
            g.otm_second = now + 1;
            build_acts_string(acts, sizeof(acts), g.otm_second);
            tx_puts(acts);
            g.otm_pending = 1;

            LOG_MSG(LOG_INFO, "TX: %s*", acts);
            LOG("TX[%02lds] %s* (total=%lu bytes)",
                elapsed, acts, g.tx_bytes_consumed);
            break;
        }

        case STATE_DRAINING:
            LOG("Draining: queue=%d mark_remaining=%d",
                tx_queued(), g.drain_mark_frames_remaining);
            break;

        case STATE_SILENCE:
            LOG("Silence: remaining=%dms, waiting for CARRIER_DOWN",
                g.silence_frames_remaining * FRAME_MS);
            break;

        default:
            break;
    }
}

/* ------------------------------------------------------------------ */
/*  Modem init / destroy                                                */
/* ------------------------------------------------------------------ */
static int modem_init(int rate)
{
    if (g.modem) {
        v22bis_free(g.modem);
        g.modem = NULL;
    }

    g.modem = v22bis_init(NULL, rate, 0, 0,
                          modem_get_bit, NULL,
                          modem_put_bit, NULL);
    if (!g.modem) {
        LOG("ERROR: v22bis_init(%d) failed", rate);
        return -1;
    }

    g.modem_rate = rate;
    return 0;
}

static void modem_destroy(void)
{
    if (g.modem) {
        v22bis_free(g.modem);
        g.modem = NULL;
    }
}

/* ------------------------------------------------------------------ */
/*  Call reset                                                          */
/* ------------------------------------------------------------------ */
static void call_reset(void)
{
    tx_clear();
    g.tx_bytes_consumed           = 0;
    g.carrier_count               = 0;
    g.retrain_count               = 0;
    g.last_second                 = 0;
    g.call_start                  = 0;
    g.frames_sent                 = 0;
    g.frames_recv                 = 0;
    g.settle_frames_remaining     = 0;
    g.drain_mark_frames_remaining = 0;
    g.silence_frames_remaining    = 0;
    g.rx_char_state               = RX_STATE_IDLE;
    g.framing_errors              = 0;
    g.disconnect_requested        = 0;
}

/* ------------------------------------------------------------------ */
/*  SIP callbacks                                                       */
/* ------------------------------------------------------------------ */
/* The call is over; the SIP side is already gone or hung up */
static void call_ended(const char *why)
{
    long duration = g.call_start ? (long)(time(NULL) - g.call_start) : 0;

    LOG("=== Call ended (%s): duration=%lds sent=%lu recv=%lu "
        "consumed=%lu bytes ===",
        why, duration, g.frames_sent, g.frames_recv, g.tx_bytes_consumed);
    LOG_CONN(LOG_NOTICE,
             "Call ended (%s): duration=%lds sent=%lu recv=%lu consumed=%lu bytes",
             why, duration, g.frames_sent, g.frames_recv, g.tx_bytes_consumed);
    LOG_MSG(LOG_NOTICE, "--- END CALL (%s, duration=%lds) ---", why, duration);

    g.state = STATE_IDLE;
    g.call  = NULL;
    modem_destroy();
}

static void on_sip_log(const char *msg)
{
    LOG("%s", msg);
    if (strstr(msg, "egist"))
        LOG_REG(LOG_NOTICE, "%s", msg);
    else if (strstr(msg, "ejected"))
        LOG_CONN(LOG_WARNING, "%s", msg);
}

/* Caller ID arrives sanitised (printable ASCII, bounded) from sip.c */
static int on_sip_incoming(sip_call_t *c, const char *caller)
{
    if (g.state != STATE_IDLE) {
        LOG("Busy (%s) - rejecting call from %s", state_name[g.state], caller);
        LOG_CONN(LOG_WARNING, "Rejected incoming call from %s: busy state=%s",
                 caller, state_name[g.state]);
        return 486;
    }

    LOG("=== Incoming call from %s ===", caller);
    LOG_CONN(LOG_NOTICE, "Incoming call: from=%s", caller);
    LOG_MSG(LOG_NOTICE, "--- BEGIN CALL from %s ---", caller);

    call_reset();
    if (modem_init(2400) != 0) {
        LOG_CONN(LOG_ERR, "Modem init failed - call rejected");
        LOG_MSG(LOG_ERR,  "--- END CALL (modem init failed) ---");
        return 500;
    }

    g.call       = c;
    g.state      = STATE_HANDSHAKE;
    g.call_start = time(NULL);
    ts_now(&g.next_tx);

    LOG_CONN(LOG_INFO,
             "Call answered: starting V.22bis handshake timeout=%ds",
             HANDSHAKE_TIMEOUT_SEC);
    return 0;
}

static void on_sip_audio(sip_call_t *c, const int16_t *pcm, int n)
{
    if (c != g.call || !call_active()) return;
    g.frames_recv++;
    process_rx_audio(pcm, n);
}

/* Lost RTP packets: keep the demodulator's timing */
static void on_sip_lost(sip_call_t *c, int samples)
{
    if (c != g.call || !call_active()) return;
    v22bis_rx_fillin(g.modem, samples);
}

static void on_sip_ended(sip_call_t *c, const char *why)
{
    if (c == g.call && g.state != STATE_IDLE)
        call_ended(why);
}

/* ------------------------------------------------------------------ */
/*  Signal handler                                                      */
/* ------------------------------------------------------------------ */
static void sig_handler(int sig)
{
    switch (sig) {
        case SIGHUP:
            /*
             * Do not log here — LOG() is not async-signal-safe.
             * Set a flag and let the main loop handle it safely.
             */
            g_reopen_logs_flag = 1;
            break;

        case SIGINT:
        case SIGTERM:
            g.running = 0;
            break;

        default:
            break;
    }
}


/* ------------------------------------------------------------------ */
/*  Main                                                                */
/* ------------------------------------------------------------------ */
int main(int argc, char *argv[])
{
    /*
     * Step 1: Initialize config with defaults
     */
    memset(&g_cfg, 0, sizeof(g_cfg));
    snprintf(g_cfg.config_file, sizeof(g_cfg.config_file),
             "%s", DEFAULT_CONFIG_FILE);

    /*
     * Step 2: Parse CLI arguments
     *         Values set here take priority over the config file.
     */
    if (cli_parse(argc, argv, &g_cfg) < 0)
        return EXIT_FAILURE;

    /*
     * Step 3: Parse config file
     *         Only fills fields not already set via CLI.
     */
    if (config_parse(&g_cfg) < 0)
        return EXIT_FAILURE;

    /*
     * Step 4: Apply defaults for optional fields
     */
    if (g_cfg.sip_port == 0) g_cfg.sip_port = DEFAULT_SIP_PORT;
    if (g_cfg.rtp_min  == 0) {
        g_cfg.rtp_min = DEFAULT_RTP_MIN;
        g_cfg.rtp_max = DEFAULT_RTP_MAX;
    }

    /*
     * Step 5: Validate — all required fields must be set
     */
    if (config_validate(&g_cfg) < 0) {
        fprintf(stderr,
                "\nMissing configuration. Provide values via:\n"
                "  Config file : %s\n"
                "  CLI options : %s --help\n",
                g_cfg.config_file, argv[0]);
        return EXIT_FAILURE;
    }

    /*
     * Step 6: Initialize syslog / journald
     */
    openlog("actsd", LOG_PID | LOG_CONS, LOG_DAEMON);

    /*
     * Step 7: Open dedicated log files
     */
    if (logs_open() < 0) {
        syslog(LOG_ERR, "Failed to open log files in %s", LOG_DIR);
        closelog();
        return EXIT_FAILURE;
    }

    signal(SIGINT,  sig_handler);
    signal(SIGTERM, sig_handler);
    signal(SIGHUP,  sig_handler);
    signal(SIGPIPE, SIG_IGN);

    /*
     * Step 9: Initialize global state
     */
    memset(&g, 0, sizeof(g));
    g.running       = 1;
    g.state         = STATE_IDLE;
    g.tx_bit_pos    = ASYNC_BIT_IDLE;
    g.rx_char_state = RX_STATE_IDLE;

    /*
     * Step 10: Log startup summary
     */
    LOG("actsd %s starting", ACTSD_VERSION);
    LOG("  Config file       : %s", g_cfg.config_file);
    LOG("  Registrar         : %s", g_cfg.registrar[0] ? g_cfg.registrar : "(none)");
    LOG("  Username          : %s", g_cfg.username[0] ? g_cfg.username : "(none)");
    LOG("  Allowed callers   : %s", g_cfg.allow[0] ? g_cfg.allow : "registrar only");
    LOG("  SIP / RTP ports   : %d/udp, %d-%d/udp",
        g_cfg.sip_port, g_cfg.rtp_min, g_cfg.rtp_max);
    if (g_cfg.public_ip[0])
        LOG("  Public IP         : %s", g_cfg.public_ip);
    LOG("  Handshake timeout : %ds", HANDSHAKE_TIMEOUT_SEC);
    LOG("  Service duration  : %ds", CALL_DURATION_SEC);
    LOG("  OTM advance       : %dms", OTM_ADVANCE_MS);
    LOG("  Modem             : V.22bis 2400bps async 8N1 %d chars/sec",
        2400 / ASYNC_BITS_PER_CHAR);
    LOG("  Logs              : %s", LOG_DIR);

    LOG_REG(LOG_INFO, "actsd %s starting: registrar=%s username=%s",
            ACTSD_VERSION, g_cfg.registrar[0] ? g_cfg.registrar : "(none)",
            g_cfg.username[0] ? g_cfg.username : "(none)");

    /*
     * Step 11: Start SIP
     */
    sip_config_t sc = {
        .port = g_cfg.sip_port, .registrar = g_cfg.registrar, .do_register = 1,
        .username = g_cfg.username, .password = g_cfg.password,
        .local_ip = g_cfg.local_ip, .public_ip = g_cfg.public_ip,
        .allow = g_cfg.allow,
        .rtp_port_min = g_cfg.rtp_min, .rtp_port_max = g_cfg.rtp_max,
        .user_agent = "actsd/" ACTSD_VERSION,
    };
    sip_handlers_t sh = {
        .on_incoming = on_sip_incoming, .on_audio = on_sip_audio,
        .on_lost = on_sip_lost, .on_ended = on_sip_ended, .log = on_sip_log,
    };
    if (sip_init(&sc, &sh) < 0) {
        logs_close();
        closelog();
        return EXIT_FAILURE;
    }

    /*
     * Step 12: Main event loop
     */
    while (g.running) {

        if (g_reopen_logs_flag) {
            g_reopen_logs_flag = 0;
            logs_reopen();
        }

        /* Fixed-rate TX, catching up at most a few frames if late */
        for (int i = 0; i < 3 && call_active() && ms_until(&g.next_tx) <= 0; i++) {
            tx_tick();
            ts_add_ms(&g.next_tx, FRAME_MS);
        }
        if (call_active() && ms_until(&g.next_tx) < -FRAME_MS)
            ts_now(&g.next_tx);

        check_per_second();

        if (g.state == STATE_HANGUP) {
            sip_hangup(g.call);
            call_ended("local hangup");
        }

        /* Wait for SIP / RTP until the next TX frame is due */
        int wait_ms = FRAME_MS;
        if (call_active()) {
            long tx_wait = ms_until(&g.next_tx);
            if (tx_wait < wait_ms)
                wait_ms = tx_wait < 0 ? 0 : (int)tx_wait;
        }
        sip_poll(wait_ms);
    }

    /*
     * Step 13: Clean shutdown
     */
    sip_shutdown();             /* hangs up and unregisters */
    modem_destroy();

    LOG("actsd stopped");
    LOG_REG(LOG_INFO, "actsd stopped");

    logs_close();
    closelog();
    return EXIT_SUCCESS;
}
