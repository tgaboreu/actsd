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
 *   - Caller IDs and caller addresses are personal data: they are
 *     written only to the connections file (kept 12 weeks by
 *     contrib/actsd.logrotate), never to stdout or syslog, which end up
 *     in the journal with its own retention.  The other logs name a
 *     call by its number (#id), which the connections file resolves.
 *
 * Calls (up to max_calls at once) each go through:
 *
 *   HANDSHAKE -> SETTLING -> CONNECTED -> DRAINING -> SILENCE -> HANGUP
 *
 *   Audio is transmitted on a fixed 20ms clock for the whole call,
 *   independent of received audio.  Every state is bounded by
 *   MAX_CALL_SEC, so a call can never block the daemon.
 *
 * On-time marker:
 *
 *   At the start of second N the time code for second N+1 is queued,
 *   followed by the on-time marker.  The modem runs sample by sample, so
 *   the start bit of the marker leaves exactly msADV before second N+1
 *   (to one V.22bis symbol, 1.7 ms): the line is held idle until then.
 *
 *   msADV starts at 50 ms.  If the caller echoes the marker (as NIST
 *   ACTS clients may), the round trip is measured and msADV becomes half
 *   of it; once three round trips agree, the marker changes from '*' to
 *   '#' ("calibrated"), as on the NIST service.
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
#include "sdnotify.h"

/* ------------------------------------------------------------------ */
/*  Version                                                             */
/* ------------------------------------------------------------------ */
#define ACTSD_VERSION           "2.2.0"

/* ------------------------------------------------------------------ */
/*  Configuration defaults                                              */
/* ------------------------------------------------------------------ */
#define DEFAULT_CONFIG_FILE     "/etc/actsd/actsd.conf"
#define DEFAULT_SIP_PORT        5060
#define DEFAULT_RTP_MIN         10000
#define DEFAULT_RTP_MAX         10099
#define DEFAULT_MAX_CALLS       4
#define MAX_CALLS_LIMIT         16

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
#define SAMPLE_RATE             8000
#define FRAME_SAMPLES           160
#define FRAME_MS                20
#define CALL_DURATION_SEC       40
#define HANDSHAKE_TIMEOUT_SEC   45

/* Hard upper bound for a call in any state */
#define MAX_CALL_SEC            (HANDSHAKE_TIMEOUT_SEC + CALL_DURATION_SEC + 15)

/* Initial on-time marker advance, and its limit after calibration */
#define OTM_ADVANCE_MS          50.0
#define OTM_ADVANCE_MAX_MS      500.0

/* Calibration: round trips kept, and how close three must agree */
#define RTT_KEEP                9
#define RTT_AGREE_MS            4.0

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

#define NS_PER_SAMPLE           (1000000000LL / SAMPLE_RATE)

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
    int  max_calls;
    int  dut1;                  /* UT1 - UTC in 0.1 s, -9..+9 */
    int  dut1_set;
    char config_file[PATH_MAX];
    int  config_file_required;  /* 1 if set explicitly via --config */
} actsd_config_t;

/* File-scope so event handlers can reference it without parameters */
static actsd_config_t g_cfg;

/* ------------------------------------------------------------------ */
/*  Calls                                                               */
/* ------------------------------------------------------------------ */
typedef struct {
    int                  used;
    unsigned             id;            /* shown in the logs as #id */
    sip_call_t          *sip;
    call_state_t         state;
    time_t               call_start;
    time_t               last_second;

    v22bis_state_t      *modem;
    int                  carrier_count;
    int                  retrain_count;

    /* TX queue */
    uint8_t              tx_bytes[8192];
    int                  tx_len;
    int                  tx_byte_pos;
    int                  tx_bit_pos;
    unsigned long        tx_bytes_consumed;

    /* Time of the sample being generated / received (UTC ns) */
    int64_t              tx_ns;
    int64_t              rx_ns;

    /* On-time marker: queued at otm_pos, due at otm_due_ns */
    int                  otm_pos;               /* -1 = none queued */
    int64_t              otm_due_ns;
    int64_t              otm_sent_ns;           /* start bit of the last one */
    int                  otm_echoed;

    /* Calibration from echoed markers */
    double               adv_ms;
    int                  calibrated;
    double               rtt_ms[RTT_KEEP];
    int                  nrtt;

    /* RX deframing */
    rx_state_t           rx_char_state;
    int                  rx_char_bits;
    int                  rx_char_bit_count;
    int64_t              rx_char_start_ns;
    int                  framing_errors;        /* in the current second */
    int                  rx_chars;              /* in the current second */
    int                  rx_echoes;

    int                  disconnect_requested;

    int                  settle_frames_remaining;
    int                  drain_mark_frames_remaining;
    int                  silence_frames_remaining;

    unsigned long        frames_sent;
    unsigned long        frames_recv;
} call_t;

static call_t calls[MAX_CALLS_LIMIT];

static struct {
    int                  ncalls;
    unsigned             next_id;
    unsigned long        calls_served;
    struct timespec      next_tx;       /* CLOCK_MONOTONIC */
} g;

/* ------------------------------------------------------------------ */
/*  Log file handles                                                    */
/* ------------------------------------------------------------------ */
static FILE *log_f_reg  = NULL;
static FILE *log_f_conn = NULL;
static FILE *log_f_msg  = NULL;

/* Set by the signal handler — checked in the main loop */
static volatile sig_atomic_t g_reopen_logs_flag = 0;
static volatile sig_atomic_t g_stop_flag = 0;

/* ------------------------------------------------------------------ */
/*  Logging                                                             */
/*                                                                      */
/*  LOG()         - general: stdout (the journal under systemd)        */
/*  CLOG()        - LOG() for a call, prefixed with its number          */
/*  LOG_REG()     - SIP registration: file + syslog                   */
/*  LOG_CONN()    - connection / handshake: file + syslog              */
/*  LOG_MSG()     - TX/RX messages: file + syslog                      */
/*  LOG_CALLER()  - caller ID / address: the connections file only     */
/* ------------------------------------------------------------------ */

#define LOG(fmt, ...) \
do { \
    time_t _t = time(NULL); \
    struct tm _tm; \
    gmtime_r(&_t, &_tm); \
    fprintf(stdout, "[%04d-%02d-%02d %02d:%02d:%02dZ] " fmt "\n", \
            _tm.tm_year+1900, _tm.tm_mon+1, _tm.tm_mday, \
            _tm.tm_hour, _tm.tm_min, _tm.tm_sec, ##__VA_ARGS__); \
    fflush(stdout); \
} while(0)

#define CLOG(c, fmt, ...)   LOG("#%u " fmt, (c)->id, ##__VA_ARGS__)

/* Write a line with timestamp to a dedicated log file */
static void log_line(FILE *f, const char *msg)
{
    char    ts[32];
    time_t  now = time(NULL);
    struct tm tm;

    if (!f) return;
    gmtime_r(&now, &tm);
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S UTC", &tm);
    fprintf(f, "[%s] %s\n", ts, msg);
    fflush(f);
}

/* Write to a dedicated log file, and to syslog unless prio < 0 */
static void log_write(FILE *f, int prio,
                      const char *category, const char *fmt, ...)
{
    va_list ap;
    char    msg[1024];

    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    log_line(f, msg);
    if (prio >= 0)
        syslog(prio, "[%s] %s", category, msg);
}

#define LOG_REG(prio, ...)  log_write(log_f_reg,  prio, "REGISTRATION", __VA_ARGS__)
#define LOG_CONN(prio, ...) log_write(log_f_conn, prio, "CONNECTION",   __VA_ARGS__)
#define LOG_MSG(prio, ...)  log_write(log_f_msg,  prio, "MESSAGE",      __VA_ARGS__)
#define LOG_CALLER(...)     log_write(log_f_conn, -1,   "CONNECTION",   __VA_ARGS__)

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

/* A whole decimal number, or -1 */
static int parse_int(const char *val, int *out)
{
    char *end;
    errno = 0;
    long v = strtol(val, &end, 10);
    if (end == val || *end || errno || v < INT_MIN || v > INT_MAX) return -1;
    *out = (int)v;
    return 0;
}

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

    char line[512];
    int  lineno = 0;
    int  bad    = 0;

    while (fgets(line, sizeof(line), f)) {
        lineno++;

        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        else if (!feof(f)) {
            fprintf(stderr, "ERROR: %s:%d: line longer than %d characters\n",
                    cfg->config_file, lineno, (int)sizeof(line) - 2);
            fclose(f);
            return -1;
        }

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
        char val[512] = {0};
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
        int rc = 0;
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
                rc = parse_int(val, &cfg->sip_port);
        } else if (strcmp(key, "rtp_ports") == 0) {
            char extra;
            if (cfg->rtp_min == 0 &&
                sscanf(val, "%d-%d%c", &cfg->rtp_min, &cfg->rtp_max, &extra) != 2)
                rc = -1;
        } else if (strcmp(key, "max_calls") == 0) {
            if (cfg->max_calls == 0)
                rc = parse_int(val, &cfg->max_calls);
        } else if (strcmp(key, "dut1") == 0) {
            if (!cfg->dut1_set) {
                rc = parse_int(val, &cfg->dut1);
                cfg->dut1_set = 1;
            }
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
        if (rc < 0) {
            fprintf(stderr, "ERROR: %s:%d: invalid value for %s: %s\n",
                    cfg->config_file, lineno, key, val);
            bad = 1;
        }
    }

    fclose(f);
    return bad ? -1 : 0;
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
    if (cfg->max_calls < 1 || cfg->max_calls > MAX_CALLS_LIMIT) {
        fprintf(stderr, "ERROR: 'max_calls' must be 1..%d.\n", MAX_CALLS_LIMIT);
        ok = 0;
    }
    if (cfg->dut1 < -9 || cfg->dut1 > 9) {
        fprintf(stderr, "ERROR: 'dut1' must be -9..9 (tenths of a second).\n");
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
        "  -w, --password=PASS    SIP password (visible to other users:\n"
        "                         prefer the configuration file)\n"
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
        "  Further keys: local_ip, public_ip, rtp_ports, max_calls (default %d),\n"
        "  dut1 (UT1 - UTC in tenths of a second, default 0).\n"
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
        "Service:\n"
        "  time.tgabor.eu — https://time.tgabor.eu\n"
        "\n",
        prog,
        DEFAULT_SIP_PORT,
        DEFAULT_CONFIG_FILE,
        DEFAULT_MAX_CALLS,
        LOG_PATH_REGISTRATION,
        LOG_PATH_CONNECTIONS,
        LOG_PATH_MESSAGES,
        prog, prog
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
                fprintf(stderr, "WARNING: a password on the command line is visible "
                        "to other users (ps); put it in the configuration file\n");
                snprintf(cfg->password, sizeof(cfg->password), "%s", optarg);
                break;
            case 'a':
                snprintf(cfg->allow, sizeof(cfg->allow), "%s", optarg);
                break;
            case 'p':
                if (parse_int(optarg, &cfg->sip_port) < 0) {
                    fprintf(stderr, "ERROR: invalid port: %s\n", optarg);
                    return -1;
                }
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
static int64_t ts_ns(const struct timespec *t)
{
    return (int64_t)t->tv_sec * 1000000000LL + t->tv_nsec;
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
/*  DST indicator (European rules: last Sunday of March / October,     */
/*  01:00 UTC)                                                          */
/* ------------------------------------------------------------------ */
static time_t last_sunday_0100(int year, int mon)
{
    struct tm tm = { 0 };
    tm.tm_year = year - 1900;
    tm.tm_mon  = mon + 1;               /* day 0 of the next month: */
    tm.tm_mday = 0;                     /* the last day of this one */
    time_t last = timegm(&tm);
    struct tm d;
    gmtime_r(&last, &d);
    return last - (time_t)d.tm_wday * 86400 + 3600;
}

static int dst_indicator(time_t t)
{
    struct tm u;
    gmtime_r(&t, &u);
    int y = u.tm_year + 1900;
    return t >= last_sunday_0100(y, 2) && t < last_sunday_0100(y, 9) ? 50 : 0;
}

/* ------------------------------------------------------------------ */
/*  ACTS time code for second t, without the on-time marker            */
/* ------------------------------------------------------------------ */
static void build_acts_string(char *buf, size_t buflen, time_t t, double adv_ms)
{
    struct tm utc;
    gmtime_r(&t, &utc);
    long mjd = (long)(t / 86400) + 40587;   /* 1970-01-01 = MJD 40587 */
    int  d   = g_cfg.dut1;

    snprintf(buf, buflen,
             "%05ld %02d-%02d-%02d %02d:%02d:%02d %02d 0 %c.%d %05.1f UTC(ACTS) ",
             mjd,
             utc.tm_year % 100,
             utc.tm_mon + 1,
             utc.tm_mday,
             utc.tm_hour,
             utc.tm_min,
             utc.tm_sec,
             dst_indicator(t),
             d < 0 ? '-' : '+', d < 0 ? -d : d,
             adv_ms);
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
    " Echo the on-time marker to calibrate the advance ('#' = calibrated)\r\n"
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
    "Calibration: echo each on-time marker back as soon as it\r\n"
    "       arrives.  The round trip is measured and msADV becomes\r\n"
    "       half of it; once it is stable the marker changes to (#).\r\n"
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
static int tx_queued(const call_t *c)
{
    return c->tx_len - c->tx_byte_pos;
}

static void tx_enqueue(call_t *c, const char *data, int len)
{
    if (c->tx_byte_pos > 0) {
        memmove(c->tx_bytes, c->tx_bytes + c->tx_byte_pos, tx_queued(c));
        c->tx_len -= c->tx_byte_pos;
        if (c->otm_pos >= 0) c->otm_pos -= c->tx_byte_pos;
        c->tx_byte_pos = 0;
    }
    if (c->tx_len + len > (int)sizeof(c->tx_bytes)) {
        CLOG(c, "WARN: TX queue full (%d free), dropping %d bytes",
             (int)sizeof(c->tx_bytes) - c->tx_len, len);
        return;
    }
    memcpy(c->tx_bytes + c->tx_len, data, len);
    c->tx_len += len;
}

static void tx_puts(call_t *c, const char *s)
{
    tx_enqueue(c, s, (int)strlen(s));
}

/* Discard queued bytes that have not started transmitting */
static void tx_drop_pending(call_t *c)
{
    c->tx_len  = c->tx_byte_pos + (c->tx_bit_pos != ASYNC_BIT_IDLE ? 1 : 0);
    c->otm_pos = -1;
}

static void tx_clear(call_t *c)
{
    c->tx_len      = 0;
    c->tx_byte_pos = 0;
    c->tx_bit_pos  = ASYNC_BIT_IDLE;
    c->otm_pos     = -1;
}

/* ------------------------------------------------------------------ */
/*  modem_get_bit() - async 8N1 TX framing                             */
/*                                                                      */
/*  Called by spandsp while it generates a sample; c->tx_ns is the time */
/*  of that sample.  The on-time marker waits (idle line, mark) until   */
/*  it is due.                                                          */
/* ------------------------------------------------------------------ */
static int modem_get_bit(void *user_data)
{
    call_t *c = user_data;

    if (c->tx_bit_pos == ASYNC_BIT_IDLE) {
        if (c->tx_byte_pos >= c->tx_len)
            return 1;
        if (c->tx_byte_pos == c->otm_pos) {
            if (c->tx_ns < c->otm_due_ns)
                return 1;                       /* not yet */
            if (c->tx_ns > c->otm_due_ns + 5000000LL) {
                /* too late to be a marker (e.g. help text before it) */
                CLOG(c, "On-time marker %.1f ms late - sent without it",
                     (c->tx_ns - c->otm_due_ns) / 1e6);
                c->tx_bytes[c->tx_byte_pos] = ' ';
            } else {
                c->otm_sent_ns = c->tx_ns;
                c->otm_echoed  = 0;
            }
            c->otm_pos = -1;
        }
        c->tx_bit_pos = ASYNC_BIT_DATA_LSB;
        return ASYNC_START_BIT;
    }

    if (c->tx_bit_pos <= ASYNC_BIT_DATA_MSB) {
        int bit = (c->tx_bytes[c->tx_byte_pos] >> (c->tx_bit_pos - 1)) & 1;
        c->tx_bit_pos++;
        return bit;
    }

    /* ASYNC_BIT_STOP */
    c->tx_byte_pos++;
    c->tx_bit_pos = ASYNC_BIT_IDLE;
    c->tx_bytes_consumed++;
    return ASYNC_STOP_BIT;
}

/* ------------------------------------------------------------------ */
/*  Calibration from an echoed on-time marker                          */
/* ------------------------------------------------------------------ */
static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void on_echo(call_t *c, int64_t start_ns)
{
    double rtt = (start_ns - c->otm_sent_ns) / 1e6;

    c->rx_echoes++;
    if (c->otm_echoed || c->otm_sent_ns == 0 || rtt <= 0 || rtt > 2 * OTM_ADVANCE_MAX_MS)
        return;
    c->otm_echoed = 1;

    if (c->nrtt == RTT_KEEP) {
        memmove(c->rtt_ms, c->rtt_ms + 1, sizeof(double) * (RTT_KEEP - 1));
        c->nrtt--;
    }
    c->rtt_ms[c->nrtt++] = rtt;

    double sorted[RTT_KEEP];
    memcpy(sorted, c->rtt_ms, sizeof(double) * c->nrtt);
    qsort(sorted, c->nrtt, sizeof(double), cmp_double);
    c->adv_ms = sorted[c->nrtt / 2] / 2;
    if (c->adv_ms > OTM_ADVANCE_MAX_MS) c->adv_ms = OTM_ADVANCE_MAX_MS;

    /* calibrated once the last three round trips agree */
    if (!c->calibrated && c->nrtt >= 3) {
        double lo = c->rtt_ms[c->nrtt - 1], hi = lo;
        for (int i = c->nrtt - 3; i < c->nrtt; i++) {
            if (c->rtt_ms[i] < lo) lo = c->rtt_ms[i];
            if (c->rtt_ms[i] > hi) hi = c->rtt_ms[i];
        }
        if (hi - lo <= RTT_AGREE_MS) {
            c->calibrated = 1;
            CLOG(c, "Calibrated: round trip %.1f ms, msADV %.1f ms", rtt, c->adv_ms);
            LOG_CONN(LOG_INFO, "#%u calibrated: round trip %.1f ms, msADV %.1f ms",
                     c->id, rtt, c->adv_ms);
        }
    }
}

/* ------------------------------------------------------------------ */
/*  on_rx_char() - handle a fully received async 8N1 character         */
/* ------------------------------------------------------------------ */
static void on_rx_char(call_t *c, uint8_t ch, int64_t start_ns)
{
    /* Only the connected phase carries meaningful data from the caller */
    if (c->state != STATE_CONNECTED) return;
    c->rx_chars++;

    switch (ch) {
        case '*':
        case '#':
            on_echo(c, start_ns);
            break;

        case '?':
            /* Ignore repeats while a help text is already queued */
            if (tx_queued(c) > (int)sizeof(ACTS_HELP)) break;
            CLOG(c, "Help request ('?') - enqueuing help menu (%d bytes)",
                 (int)(sizeof(ACTS_HELP) - 1));
            LOG_MSG(LOG_INFO, "#%u RX: ?", c->id);
            tx_puts(c, ACTS_HELP);
            break;

        case '%':
            if (!c->disconnect_requested) {
                CLOG(c, "Disconnect request ('%%') - will disconnect at "
                     "next on-time marker");
                LOG_MSG(LOG_INFO, "#%u RX: %%", c->id);
                c->disconnect_requested = 1;
            }
            break;

        default:
            break;
    }
}

/* ------------------------------------------------------------------ */
/*  modem_put_bit() - async 8N1 RX deframing + status events           */
/*                                                                      */
/*  Called by spandsp while it processes a received sample; c->rx_ns is */
/*  the time of that sample.                                            */
/* ------------------------------------------------------------------ */
static void modem_put_bit(void *user_data, int bit)
{
    call_t *c = user_data;
    long elapsed = (long)(time(NULL) - c->call_start);

    if (bit < 0) {
        switch (bit) {

            case SIG_STATUS_CARRIER_UP:
                c->carrier_count++;
                CLOG(c, "V.22bis: CARRIER UP (event #%d, elapsed=%lds, state=%s)",
                     c->carrier_count, elapsed, state_name[c->state]);
                LOG_CONN(LOG_INFO,
                         "#%u carrier up: event=#%d elapsed=%lds state=%s",
                         c->id, c->carrier_count, elapsed, state_name[c->state]);
                break;

            case SIG_STATUS_TRAINING_SUCCEEDED:
                /* Reported by the TX side once it starts pulling data bits */
                if (c->state != STATE_HANDSHAKE) break;
                CLOG(c, "V.22bis: TRAINING SUCCEEDED after %lds - settling for %dms",
                     elapsed, TRAINING_SETTLE_FRAMES * FRAME_MS);
                LOG_CONN(LOG_NOTICE,
                         "#%u V.22bis training succeeded: 2400 bps after %lds",
                         c->id, elapsed);
                c->state                   = STATE_SETTLING;
                c->settle_frames_remaining = TRAINING_SETTLE_FRAMES;
                break;

            case SIG_STATUS_TRAINING_FAILED:
                CLOG(c, "V.22bis: TRAINING FAILED (elapsed=%lds)", elapsed);
                LOG_CONN(LOG_WARNING,
                         "#%u V.22bis training failed: elapsed=%lds", c->id, elapsed);
                break;

            case SIG_STATUS_CARRIER_DOWN:
                /* spandsp restarts the whole modem (RX and TX) here */
                if (c->state == STATE_HANDSHAKE || c->state == STATE_SETTLING) {
                    CLOG(c, "V.22bis: CARRIER DOWN during %s - retraining "
                         "(elapsed=%lds)", state_name[c->state], elapsed);
                    c->state = STATE_HANDSHAKE;
                } else if (c->state != STATE_IDLE && c->state != STATE_HANGUP) {
                    CLOG(c, "V.22bis: CARRIER DOWN in %s - hanging up",
                         state_name[c->state]);
                    LOG_CONN(LOG_NOTICE, "#%u carrier down: state=%s - hanging up",
                             c->id, state_name[c->state]);
                    c->state = STATE_HANGUP;
                }
                break;

            case SIG_STATUS_MODEM_RETRAIN_OCCURRED:
                c->retrain_count++;
                CLOG(c, "V.22bis: RETRAIN #%d (elapsed=%lds)",
                     c->retrain_count, elapsed);
                LOG_CONN(LOG_WARNING,
                         "#%u V.22bis retrain #%d: elapsed=%lds",
                         c->id, c->retrain_count, elapsed);
                tx_clear(c);
                c->state         = STATE_HANDSHAKE;
                c->rx_char_state = RX_STATE_IDLE;
                break;

            default:
                break;
        }
        return;
    }

    switch (c->rx_char_state) {

        case RX_STATE_IDLE:
            if (bit == 0) {
                c->rx_char_state     = RX_STATE_DATA;
                c->rx_char_bits      = 0;
                c->rx_char_bit_count = 0;
                c->rx_char_start_ns  = c->rx_ns;
            }
            break;

        case RX_STATE_DATA:
            c->rx_char_bits |= (bit & 1) << c->rx_char_bit_count;
            c->rx_char_bit_count++;
            if (c->rx_char_bit_count == 8)
                c->rx_char_state = RX_STATE_STOP;
            break;

        case RX_STATE_STOP:
            if (bit == 1)
                on_rx_char(c, (uint8_t)c->rx_char_bits, c->rx_char_start_ns);
            else
                c->framing_errors++;
            c->rx_char_state = RX_STATE_IDLE;
            break;
    }
}

/* ------------------------------------------------------------------ */
/*  Audio                                                               */
/* ------------------------------------------------------------------ */
static int call_active(const call_t *c)
{
    return c->used && c->state != STATE_IDLE && c->state != STATE_HANGUP;
}

static void process_rx_audio(call_t *c, const int16_t *pcm, int n)
{
    if (c->frames_recv > 0 && c->frames_recv % AUDIO_FRAME_LOG_INTERVAL == 0) {
        int32_t peak = 0;
        int64_t sum  = 0;
        for (int i = 0; i < n; i++) {
            int32_t s = abs(pcm[i]);
            if (s > peak) peak = s;
            sum += (int64_t)pcm[i] * pcm[i];
        }
        double rms_dbfs = 10.0 * log10((double)sum / n / (32768.0 * 32768.0)
                                       + 1e-30);
        CLOG(c, "rx_level: peak=%d rms=%.1f dBFS recv=%lu sent=%lu state=%s queue=%d",
             peak, rms_dbfs, c->frames_recv, c->frames_sent,
             state_name[c->state], tx_queued(c));
    }

    /* One sample at a time, so the bit callbacks know their time */
    struct timespec t0;
    sip_rx_time(c->sip, &t0);
    for (int i = 0; i < n && c->modem; i++) {
        int16_t s = pcm[i];
        c->rx_ns = ts_ns(&t0) + i * NS_PER_SAMPLE;
        v22bis_rx(c->modem, &s, 1);
    }
}

/* frame_ns: UTC time of the frame's first sample */
static void send_audio_frame(call_t *c, int64_t frame_ns)
{
    int16_t pcm[FRAME_SAMPLES];

    memset(pcm, 0, sizeof(pcm));
    if (c->state != STATE_SILENCE) {
        for (int i = 0; i < FRAME_SAMPLES; i++) {
            c->tx_ns = frame_ns + i * NS_PER_SAMPLE;
            v22bis_tx(c->modem, &pcm[i], 1);
        }
    }

    sip_send_audio(c->sip, pcm, FRAME_SAMPLES);
    c->frames_sent++;
}

/* ------------------------------------------------------------------ */
/*  tx_tick() - runs every FRAME_MS while a call is active             */
/* ------------------------------------------------------------------ */
static void tx_tick(call_t *c, int64_t frame_ns)
{
    if (c->state == STATE_SETTLING && --c->settle_frames_remaining <= 0) {
        LOG_CONN(LOG_NOTICE, "#%u data link established: 2400 bps (settle=%dms)",
                 c->id, TRAINING_SETTLE_FRAMES * FRAME_MS);
        tx_clear(c);
        tx_puts(c, ACTS_BANNER);
        c->state       = STATE_CONNECTED;
        c->last_second = time(NULL);
        CLOG(c, "=== Data link ESTABLISHED at 2400 bps, banner %d bytes ===",
             tx_queued(c));
    }

    if (c->state == STATE_DRAINING && tx_queued(c) == 0) {
        if (c->drain_mark_frames_remaining == 0) {
            c->drain_mark_frames_remaining = POST_DRAIN_MARK_FRAMES;
            CLOG(c, "Queue drained - %d frames (%dms) MARK to flush pipeline",
                 POST_DRAIN_MARK_FRAMES, POST_DRAIN_MARK_FRAMES * FRAME_MS);
        }
        if (--c->drain_mark_frames_remaining <= 0) {
            c->state                    = STATE_SILENCE;
            c->silence_frames_remaining = CARRIER_DROP_SILENCE_FRAMES;
            CLOG(c, "MARK complete - silence until CARRIER_DOWN "
                 "(safety timeout %dms)", CARRIER_DROP_SILENCE_FRAMES * FRAME_MS);
        }
    }

    if (c->state == STATE_SILENCE && --c->silence_frames_remaining <= 0) {
        CLOG(c, "WARN: Silence safety timeout (%dms) - "
             "CARRIER_DOWN never received - hanging up anyway",
             CARRIER_DROP_SILENCE_FRAMES * FRAME_MS);
        c->state = STATE_HANGUP;
        return;
    }

    send_audio_frame(c, frame_ns);
}

/* ------------------------------------------------------------------ */
/*  Per-second logic                                                    */
/* ------------------------------------------------------------------ */
static void start_goodbye(call_t *c, const char *msg)
{
    tx_drop_pending(c);
    tx_puts(c, msg);
    c->state                       = STATE_DRAINING;
    c->drain_mark_frames_remaining = 0;
}

static void check_per_second(call_t *c, time_t now)
{
    long elapsed = (long)(now - c->call_start);

    if (now == c->last_second) return;
    c->last_second = now;

    if (elapsed >= MAX_CALL_SEC) {
        CLOG(c, "Call watchdog: still in %s after %lds - hanging up",
             state_name[c->state], elapsed);
        LOG_CONN(LOG_WARNING, "#%u call watchdog: state=%s after %lds",
                 c->id, state_name[c->state], elapsed);
        c->state = STATE_HANGUP;
        return;
    }

    int framing_errors = c->framing_errors;
    c->framing_errors  = 0;
    if (framing_errors >= LINE_LOST_FRAMING_ERRORS &&
        c->state != STATE_HANDSHAKE && c->state != STATE_SETTLING) {
        CLOG(c, "Line lost: %d framing errors/s in %s - hanging up",
             framing_errors, state_name[c->state]);
        LOG_CONN(LOG_NOTICE, "#%u line lost: %d framing errors/s state=%s - hanging up",
                 c->id, framing_errors, state_name[c->state]);
        c->state = STATE_HANGUP;
        return;
    }

    /* One line per second about what the caller sent, not one per byte */
    if (c->rx_chars) {
        CLOG(c, "RX: %d char%s (%d echoed marker%s)", c->rx_chars,
             c->rx_chars == 1 ? "" : "s", c->rx_echoes, c->rx_echoes == 1 ? "" : "s");
        c->rx_chars  = 0;
        c->rx_echoes = 0;
    }

    switch (c->state) {

        case STATE_HANDSHAKE:
        case STATE_SETTLING:
            if (elapsed >= HANDSHAKE_TIMEOUT_SEC) {
                CLOG(c, "Handshake TIMEOUT after %lds", elapsed);
                LOG_CONN(LOG_WARNING,
                         "#%u V.22bis handshake timeout after %lds", c->id, elapsed);
                c->state = STATE_HANGUP;
            }
            break;

        case STATE_CONNECTED: {
            if (c->disconnect_requested) {
                CLOG(c, "Disconnect requested by remote ('%%')");
                start_goodbye(c, "\r\nDisconnect requested. Goodbye.\r\n");
                break;
            }

            if (elapsed >= CALL_DURATION_SEC) {
                CLOG(c, "Service time limit (%ds) reached", CALL_DURATION_SEC);
                start_goodbye(c, "\r\nService time limit reached. Goodbye.\r\n");
                break;
            }

            /* Banner or help still going out: skip this second's code */
            if (tx_queued(c) > 0) {
                CLOG(c, "TX[%02lds] busy (%d bytes queued) - no time code",
                     elapsed, tx_queued(c));
                break;
            }

            /* Code for the next second, then the marker due msADV before it */
            char acts[128];
            char mark = c->calibrated ? '#' : '*';
            time_t otm_second = now + 1;
            build_acts_string(acts, sizeof(acts), otm_second, c->adv_ms);
            tx_puts(c, acts);
            c->otm_pos    = c->tx_len;
            c->otm_due_ns = (int64_t)otm_second * 1000000000LL
                          - (int64_t)(c->adv_ms * 1e6);
            tx_enqueue(c, &mark, 1);
            tx_puts(c, "\r\n");

            LOG_MSG(LOG_INFO, "#%u TX: %s%c", c->id, acts, mark);
            break;
        }

        case STATE_DRAINING:
            CLOG(c, "Draining: queue=%d mark_remaining=%d",
                 tx_queued(c), c->drain_mark_frames_remaining);
            break;

        default:
            break;
    }
}

/* ------------------------------------------------------------------ */
/*  Calls                                                               */
/* ------------------------------------------------------------------ */
static call_t *find_call(const sip_call_t *s)
{
    for (int i = 0; i < MAX_CALLS_LIMIT; i++)
        if (calls[i].used && calls[i].sip == s) return &calls[i];
    return NULL;
}

/* The call is over; the SIP side is already gone or hung up */
static void call_ended(call_t *c, const char *why)
{
    long duration = c->call_start ? (long)(time(NULL) - c->call_start) : 0;

    CLOG(c, "=== Call ended (%s): duration=%lds sent=%lu recv=%lu "
         "consumed=%lu bytes, msADV %.1f ms%s ===",
         why, duration, c->frames_sent, c->frames_recv, c->tx_bytes_consumed,
         c->adv_ms, c->calibrated ? " (calibrated)" : "");
    LOG_CONN(LOG_NOTICE,
             "#%u call ended (%s): duration=%lds sent=%lu recv=%lu consumed=%lu bytes "
             "msADV=%.1f calibrated=%d",
             c->id, why, duration, c->frames_sent, c->frames_recv,
             c->tx_bytes_consumed, c->adv_ms, c->calibrated);
    LOG_MSG(LOG_NOTICE, "#%u --- END CALL (%s, duration=%lds) ---", c->id, why, duration);

    if (c->modem) v22bis_free(c->modem);
    memset(c, 0, sizeof(*c));
    g.ncalls--;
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
static int on_sip_incoming(sip_call_t *s, const char *caller)
{
    call_t *c = NULL;
    if (g.ncalls < g_cfg.max_calls)
        for (int i = 0; i < MAX_CALLS_LIMIT && !c; i++)
            if (!calls[i].used) c = &calls[i];
    if (!c) {
        LOG("Busy (%d calls) - rejecting a call", g.ncalls);
        return 486;                     /* logged by on_sip_rejected */
    }

    memset(c, 0, sizeof(*c));
    c->modem = v22bis_init(NULL, 2400, 0, 0, modem_get_bit, c, modem_put_bit, c);
    if (!c->modem) {
        LOG("ERROR: v22bis_init failed - call rejected");
        return 500;
    }

    c->used          = 1;
    c->id            = ++g.next_id;
    c->sip           = s;
    c->state         = STATE_HANDSHAKE;
    c->call_start    = time(NULL);
    c->tx_bit_pos    = ASYNC_BIT_IDLE;
    c->otm_pos       = -1;
    c->adv_ms        = OTM_ADVANCE_MS;
    c->rx_char_state = RX_STATE_IDLE;

    if (g.ncalls++ == 0)
        clock_gettime(CLOCK_MONOTONIC, &g.next_tx);
    g.calls_served++;

    CLOG(c, "=== Incoming call (%d active) ===", g.ncalls);
    LOG_CALLER("#%u incoming call: from=%s", c->id, caller);
    LOG_MSG(LOG_NOTICE, "#%u --- BEGIN CALL ---", c->id);
    return 0;
}

/* A refused call: who it was goes to the connections file only */
static void on_sip_rejected(const char *caller, int status, const char *why)
{
    LOG_CALLER("Rejected call from %s: %d %s", caller, status, why);
}

static void on_sip_audio(sip_call_t *s, const int16_t *pcm, int n)
{
    call_t *c = find_call(s);
    if (!c || !call_active(c)) return;
    c->frames_recv++;
    process_rx_audio(c, pcm, n);
}

/* Lost RTP packets: keep the demodulator's timing */
static void on_sip_lost(sip_call_t *s, int samples)
{
    call_t *c = find_call(s);
    if (!c || !call_active(c)) return;
    v22bis_rx_fillin(c->modem, samples);
}

static void on_sip_ended(sip_call_t *s, const char *why)
{
    call_t *c = find_call(s);
    if (c) call_ended(c, why);
}

static void update_status(void)
{
    char st[200];
    int reg = sip_registration_state();
    snprintf(st, sizeof(st), "%s; %d call%s active, %lu served",
             reg == 1 ? "registered" : reg == 0 ? "NOT registered (retrying)" :
             g_cfg.registrar[0] ? "registering" : "direct calls only",
             g.ncalls, g.ncalls == 1 ? "" : "s", g.calls_served);
    sdn_status(st);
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
            g_stop_flag = 1;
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
    if (g_cfg.sip_port  == 0) g_cfg.sip_port  = DEFAULT_SIP_PORT;
    if (g_cfg.max_calls == 0) g_cfg.max_calls = DEFAULT_MAX_CALLS;
    if (g_cfg.rtp_min   == 0) {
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
     * Step 8: Log startup summary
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
    LOG("  Calls at once     : %d", g_cfg.max_calls);
    LOG("  Handshake timeout : %ds", HANDSHAKE_TIMEOUT_SEC);
    LOG("  Service duration  : %ds", CALL_DURATION_SEC);
    LOG("  OTM advance       : %.0fms, calibrated by echo", OTM_ADVANCE_MS);
    LOG("  DUT1              : %+.1fs", g_cfg.dut1 / 10.0);
    LOG("  Modem             : V.22bis 2400bps async 8N1 %d chars/sec",
        2400 / ASYNC_BITS_PER_CHAR);
    LOG("  Logs              : %s", LOG_DIR);

    LOG_REG(LOG_INFO, "actsd %s starting: registrar=%s username=%s",
            ACTSD_VERSION, g_cfg.registrar[0] ? g_cfg.registrar : "(none)",
            g_cfg.username[0] ? g_cfg.username : "(none)");

    /*
     * Step 9: Start SIP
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
        .on_lost = on_sip_lost, .on_ended = on_sip_ended,
        .on_rejected = on_sip_rejected, .log = on_sip_log,
    };
    if (sip_init(&sc, &sh) < 0) {
        logs_close();
        closelog();
        return EXIT_FAILURE;
    }
    sdn_send("READY=1");

    /*
     * Step 10: Main event loop
     */
    time_t last_status = 0, last_log = time(NULL);
    while (!g_stop_flag) {

        sdn_watchdog();
        if (g_reopen_logs_flag) {
            g_reopen_logs_flag = 0;
            logs_reopen();
        }

        time_t now = time(NULL);
        if (now != last_status) {
            last_status = now;
            update_status();
        }
        if (now - last_log >= 3600) {
            int reg = sip_registration_state();
            last_log = now;
            LOG("Status: %s, %d calls active, %lu served since start",
                reg == 1 ? "registered" : reg == 0 ? "NOT registered" : "no registration",
                g.ncalls, g.calls_served);
        }

        /* Fixed-rate TX shared by all calls, catching up a few frames if late */
        for (int k = 0; k < 3 && g.ncalls > 0 && ms_until(&g.next_tx) <= 0; k++) {
            /* UTC time of this frame: now, less how late it is */
            struct timespec mono, rt;
            clock_gettime(CLOCK_MONOTONIC, &mono);
            clock_gettime(CLOCK_REALTIME, &rt);
            int64_t frame_ns = ts_ns(&rt) - (ts_ns(&mono) - ts_ns(&g.next_tx));

            for (int i = 0; i < MAX_CALLS_LIMIT; i++)
                if (call_active(&calls[i]))
                    tx_tick(&calls[i], frame_ns);
            ts_add_ms(&g.next_tx, FRAME_MS);
        }
        if (g.ncalls > 0 && ms_until(&g.next_tx) < -FRAME_MS)
            clock_gettime(CLOCK_MONOTONIC, &g.next_tx);

        for (int i = 0; i < MAX_CALLS_LIMIT; i++) {
            call_t *c = &calls[i];
            if (call_active(c))
                check_per_second(c, now);
            if (c->used && c->state == STATE_HANGUP) {
                sip_hangup(c->sip);
                call_ended(c, "local hangup");
            }
        }

        /* Wait for SIP / RTP until the next TX frame is due */
        int wait_ms = FRAME_MS;
        if (g.ncalls > 0) {
            long tx_wait = ms_until(&g.next_tx);
            if (tx_wait < wait_ms)
                wait_ms = tx_wait < 0 ? 0 : (int)tx_wait;
        }
        sip_poll(wait_ms);
    }

    /*
     * Step 11: Clean shutdown
     */
    sdn_send("STOPPING=1");
    for (int i = 0; i < MAX_CALLS_LIMIT; i++)
        if (calls[i].used) {
            sip_hangup(calls[i].sip);
            call_ended(&calls[i], "shutdown");
        }
    sip_shutdown();             /* unregisters */

    LOG("actsd stopped");
    LOG_REG(LOG_INFO, "actsd stopped");

    logs_close();
    closelog();
    return EXIT_SUCCESS;
}
