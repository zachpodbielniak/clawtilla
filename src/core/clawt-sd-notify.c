/*
 * clawt-sd-notify.c - Telling systemd that the daemon is up and alive
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "core/clawt-sd-notify.h"

#include <errno.h>
#include <stddef.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

struct _ClawtSdNotify {
    gint                fd;            /* -1: nobody to tell */
    struct sockaddr_un  address;
    socklen_t           address_len;
    guint64             watchdog_usec; /* 0: no watchdog asked for */
    GSource            *watchdog;
    gboolean            ready_sent;
    gboolean            failure_logged;
};

/*
 * One datagram, never waited for.  A failure is logged once, at debug
 * level: there is nothing to do about it, and a line per ping would fill
 * the journal.
 */
static void
sd_notify_send(ClawtSdNotify *self, const gchar *state)
{
    if (self == NULL || self->fd < 0)
        return;

    if (sendto(self->fd, state, strlen(state), MSG_DONTWAIT | MSG_NOSIGNAL,
               (const struct sockaddr *)&self->address,
               self->address_len) >= 0)
        return;

    if (!self->failure_logged) {
        self->failure_logged = TRUE;
        g_debug("sd_notify: could not send to $NOTIFY_SOCKET: %s",
                g_strerror(errno));
    }
}

/*
 * Fills in the address for @path.  A leading "@" names a socket in the
 * abstract namespace: it becomes a NUL byte, and the length stops at the
 * last byte of the name, because every byte counted is part of it.
 */
static gboolean
sd_notify_set_address(ClawtSdNotify *self, const gchar *path)
{
    gsize len = strlen(path);

    if ((path[0] != '/' && path[0] != '@') || len < 2 ||
        len >= sizeof self->address.sun_path)
        return FALSE;

    self->address.sun_family = AF_UNIX;
    memcpy(self->address.sun_path, path, len);

    if (path[0] == '@')
        self->address.sun_path[0] = '\0';
    else
        len++; /* the terminating NUL of a filesystem path */

    self->address_len =
        (socklen_t)(offsetof(struct sockaddr_un, sun_path) + len);

    return TRUE;
}

/*
 * $WATCHDOG_USEC, unless $WATCHDOG_PID says it was meant for another
 * process.
 */
static guint64
sd_notify_watchdog_from_env(void)
{
    const gchar *usec = g_getenv("WATCHDOG_USEC");
    const gchar *pid = g_getenv("WATCHDOG_PID");
    guint64 value = 0;

    if (usec == NULL ||
        !g_ascii_string_to_unsigned(usec, 10, 1, G_MAXINT64, &value, NULL))
        return 0;

    if (pid != NULL &&
        g_ascii_strtoll(pid, NULL, 10) != (gint64)getpid())
        return 0;

    return value;
}

/*
 * clawt_sd_notify_new:
 *
 * Reads $NOTIFY_SOCKET, $WATCHDOG_USEC and $WATCHDOG_PID once, opens the
 * socket, and removes the three from the environment: they are addressed
 * to this process, and a child that inherited them (podman, notably,
 * which then waits for its container to report ready) would act on them.
 *
 * With $NOTIFY_SOCKET unset or unusable every later call does nothing.
 *
 * Returns: (transfer full): a new #ClawtSdNotify, never %NULL
 */
ClawtSdNotify *
clawt_sd_notify_new(void)
{
    ClawtSdNotify *self = g_new0(ClawtSdNotify, 1);
    const gchar *path = g_getenv("NOTIFY_SOCKET");

    self->fd = -1;

    if (path != NULL && sd_notify_set_address(self, path)) {
        self->fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);

        if (self->fd < 0)
            g_debug("sd_notify: no socket: %s", g_strerror(errno));

        self->watchdog_usec = sd_notify_watchdog_from_env();
    }

    g_unsetenv("NOTIFY_SOCKET");
    g_unsetenv("WATCHDOG_USEC");
    g_unsetenv("WATCHDOG_PID");

    return self;
}

/* The ping and nothing else: it stands for "the loop is dispatching". */
static gboolean
on_watchdog_tick(gpointer user_data)
{
    sd_notify_send(user_data, "WATCHDOG=1");

    return G_SOURCE_CONTINUE;
}

/*
 * clawt_sd_notify_ready:
 * @self: (nullable): a #ClawtSdNotify
 * @context: (nullable): the main context whose liveness the watchdog
 *     reports
 *
 * Sends READY=1, and if systemd asked for a watchdog, starts pinging it
 * from @context at half the interval.  Only the first call does anything.
 */
void
clawt_sd_notify_ready(ClawtSdNotify *self, GMainContext *context)
{
    guint interval_ms;

    if (self == NULL || self->fd < 0 || self->ready_sent)
        return;

    self->ready_sent = TRUE;
    sd_notify_send(self, "READY=1");

    if (self->watchdog_usec == 0)
        return;

    interval_ms = (guint)CLAMP(self->watchdog_usec / 2000, 1, G_MAXINT);

    self->watchdog = g_timeout_source_new(interval_ms);
    g_source_set_name(self->watchdog, "clawt-sd-watchdog");
    g_source_set_callback(self->watchdog, on_watchdog_tick, self, NULL);
    g_source_attach(self->watchdog, context);
}

/*
 * clawt_sd_notify_extend_start:
 * @self: (nullable): a #ClawtSdNotify
 *
 * Asks systemd to wait %CLAWT_SD_NOTIFY_START_EXTENSION_USEC longer for
 * READY=1, so a fleet that takes a while to start is not killed part way.
 * Does nothing once READY=1 has been sent.
 */
void
clawt_sd_notify_extend_start(ClawtSdNotify *self)
{
    g_autofree gchar *state = NULL;

    if (self == NULL || self->ready_sent)
        return;

    state = g_strdup_printf("EXTEND_TIMEOUT_USEC=%" G_GINT64_FORMAT,
                            (gint64)CLAWT_SD_NOTIFY_START_EXTENSION_USEC);
    sd_notify_send(self, state);
}

static void
sd_notify_stop_watchdog(ClawtSdNotify *self)
{
    if (self->watchdog != NULL) {
        g_source_destroy(self->watchdog);
        g_clear_pointer(&self->watchdog, g_source_unref);
    }
}

/*
 * clawt_sd_notify_stopping:
 * @self: (nullable): a #ClawtSdNotify
 *
 * Stops the watchdog pings and sends STOPPING=1.
 */
void
clawt_sd_notify_stopping(ClawtSdNotify *self)
{
    if (self == NULL)
        return;

    sd_notify_stop_watchdog(self);
    sd_notify_send(self, "STOPPING=1");
}

/*
 * clawt_sd_notify_draining:
 * @self: (nullable): a #ClawtSdNotify
 *
 * Sends STOPPING=1 and leaves the watchdog pinging (VENTURE #230): a
 * daemon draining its turns before a stop is still iterating its loop,
 * and systemd should go on seeing it alive until it really stops.
 * clawt_sd_notify_stopping() ends the pings when it does.
 */
void
clawt_sd_notify_draining(ClawtSdNotify *self)
{
    if (self == NULL)
        return;

    sd_notify_send(self, "STOPPING=1");
}

/*
 * clawt_sd_notify_free:
 * @self: (nullable) (transfer full): a #ClawtSdNotify
 *
 * Removes the watchdog source and closes the socket.
 */
void
clawt_sd_notify_free(ClawtSdNotify *self)
{
    if (self == NULL)
        return;

    sd_notify_stop_watchdog(self);

    if (self->fd >= 0)
        close(self->fd);

    g_free(self);
}
