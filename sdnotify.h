/*
 * sdnotify.h - systemd service notifications without libsystemd
 *
 * Shared by actsd, actsc and utbd; the file is identical in all three
 * source trees.  Outside systemd (no NOTIFY_SOCKET) every call does
 * nothing.
 *
 *   sdn_send("READY=1")          once the service is up
 *   sdn_status("...")            STATUS= line for 'systemctl status'
 *   sdn_watchdog()               call often; pings at half WatchdogSec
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
#ifndef ACTS_SDNOTIFY_H
#define ACTS_SDNOTIFY_H

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>

static inline void sdn_send(const char *msg)
{
    const char *path = getenv("NOTIFY_SOCKET");
    struct sockaddr_un a;
    size_t len;
    int fd;

    if (!path || !path[0]) return;
    len = strlen(path);
    if (len >= sizeof(a.sun_path)) return;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    memcpy(a.sun_path, path, len);
    if (a.sun_path[0] == '@') a.sun_path[0] = '\0';     /* abstract socket */

    fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    if (sendto(fd, msg, strlen(msg), MSG_NOSIGNAL, (struct sockaddr *)&a,
               (socklen_t)(offsetof(struct sockaddr_un, sun_path) + len)) < 0) {
        /* nothing useful to do: systemd will notice the missing ping */
    }
    close(fd);
}

static inline void sdn_status(const char *status)
{
    char msg[512];
    snprintf(msg, sizeof(msg), "STATUS=%s", status);
    sdn_send(msg);
}

static inline void sdn_watchdog(void)
{
    static long interval_ms = -1;
    static struct timespec last;
    struct timespec now;

    if (interval_ms < 0) {
        const char *usec = getenv("WATCHDOG_USEC");
        interval_ms = usec ? atol(usec) / 2000 : 0;
    }
    if (interval_ms <= 0) return;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if ((now.tv_sec - last.tv_sec) * 1000L + (now.tv_nsec - last.tv_nsec) / 1000000L
            < interval_ms)
        return;
    last = now;
    sdn_send("WATCHDOG=1");
}

#endif
