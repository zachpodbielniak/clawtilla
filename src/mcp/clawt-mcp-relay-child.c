/*
 * clawt-mcp-relay-child.c - The server a stdio relay runs
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A stdio MCP server is supposed to exit when its stdin closes, and plenty
 * do not: one holding a timer, a socket or an ssh session has no reason to
 * notice.  An agent's CLI starts its servers again every turn, so each one
 * left behind is another process holding a live credential.
 */

#include "clawtilla.h"
#include "clawt-descriptors.h"
#include "mcp/clawt-mcp-relay-child-private.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/prctl.h>
#elif defined(__FreeBSD__)
#include <sys/procctl.h>
#endif

#include <gio/gunixinputstream.h>
#include <gio/gunixoutputstream.h>
#include <glib-unix.h>

/*
 * How long the group has between being asked and being killed.  Under the
 * two seconds an MCP client commonly leaves between its SIGTERM and its
 * SIGKILL, so the relay is still there to do the killing.
 */
#define END_GRACE_USEC (1500 * G_TIME_SPAN_MILLISECOND)

/* And once somebody has asked twice: the next signal is the last one. */
#define END_HURRY_USEC (250 * G_TIME_SPAN_MILLISECOND)

#define END_POLL_MSEC 10

static const gint watched_signals[] = { SIGTERM, SIGINT, SIGHUP };

struct _ClawtMcpRelayChild {
	/*
	 * The server, leading its own session and group.  It is not reaped
	 * until the group is ended: unreaped, its pid -- which is the group's
	 * id -- cannot become somebody else's.
	 */
	GPid              pid;
	gboolean          reaped;
	gboolean          ended;
	GMutex            lock;

	/* The signal watch: a pipe the handler writes and a thread reads. */
	gint              wake[2];
	GThread          *watcher;
	struct sigaction  before[G_N_ELEMENTS(watched_signals)];
	gboolean          watching[G_N_ELEMENTS(watched_signals)];
};

/* Where the handler writes; -1 while nothing is watched. */
static volatile sig_atomic_t signal_fd = -1;

static void
on_signal(int number)
{
	gint saved = errno;
	guint8 byte = (guint8)number;
	gssize wrote = 0;

	/* A write that fails leaves nobody to tell, from in here. */
	if (signal_fd >= 0)
		wrote = write((int)signal_fd, &byte, 1);

	(void)wrote;
	errno = saved;
}

/* Between fork and exec: async-signal-safe only. */
static void
child_setup(gpointer user_data)
{
	pid_t parent = (pid_t)GPOINTER_TO_INT(user_data);

	/*
	 * A session of its own, so the whole of it can be ended by one id
	 * whatever it forks.  A session rather than a group: a background
	 * group that touches the terminal an agent runs in is stopped by it.
	 */
	(void)setsid();

	/* The relay killed outright still takes the server with it. */
#if defined(__linux__)
	(void)prctl(PR_SET_PDEATHSIG, SIGTERM);
#elif defined(__FreeBSD__)
	{
		int sig = SIGTERM;

		(void)procctl(P_PID, 0, PROC_PDEATHSIG_CTL, &sig);
	}
#endif
	/* Killed before that was armed. */
	if (getppid() != parent)
		_exit(1);

	/* The relay ignores it; the server is owed the usual. */
	(void)signal(SIGPIPE, SIG_DFL);
	clawt_descriptors_restore();
}

/* Whether anything of the group is still running.  Reaps the leader. */
static gboolean
group_is_alive(ClawtMcpRelayChild *self)
{
	if (!self->reaped) {
		pid_t got = waitpid(self->pid, NULL, WNOHANG);

		if (got == 0)
			return TRUE;

		if (got < 0 && errno == EINTR)
			return TRUE;

		self->reaped = TRUE;
	}

	/* What is left of it holds the id, so the id is still the group's. */
	return kill(-self->pid, 0) == 0;
}

/*
 * SIGTERM to all of it, then SIGKILL to what is left.  @hurry, when it is
 * a descriptor, is where another signal to the relay shortens the wait.
 */
static void
end_group(ClawtMcpRelayChild *self, gint hurry)
{
	gint64 deadline;

	g_mutex_lock(&self->lock);

	if (self->ended) {
		g_mutex_unlock(&self->lock);
		return;
	}

	/* Before anything is reaped, while the id is surely ours. */
	(void)kill(-self->pid, SIGTERM);
	deadline = g_get_monotonic_time() + END_GRACE_USEC;

	while (group_is_alive(self)) {
		struct pollfd wait = { hurry, POLLIN, 0 };
		guint8 byte;

		if (g_get_monotonic_time() >= deadline) {
			(void)kill(-self->pid, SIGKILL);
			break;
		}

		if (poll(&wait, hurry >= 0 ? 1 : 0, END_POLL_MSEC) > 0 &&
		    read(hurry, &byte, 1) == 1)
			deadline = MIN(deadline,
			               g_get_monotonic_time() + END_HURRY_USEC);
	}

	if (!self->reaped) {
		while (waitpid(self->pid, NULL, 0) < 0 && errno == EINTR)
			;

		self->reaped = TRUE;
	}

	self->ended = TRUE;
	g_mutex_unlock(&self->lock);
}

/*
 * Waits for a signal and ends the group for it.
 *
 * A thread rather than a source on the relay's loop, because the loop is
 * not always turning: it waits inside an approval for as long as a person
 * takes, and inside a write for as long as the other side does not read.
 */
static gpointer
watch_signals(gpointer data)
{
	ClawtMcpRelayChild *self = data;
	guint8 byte = 0;

	while (read(self->wake[0], &byte, 1) < 0 && errno == EINTR)
		;

	if (byte == 0)
		return NULL;

	end_group(self, self->wake[0]);

	/* The relay then ends as that signal ends any program. */
	(void)signal((int)byte, SIG_DFL);
	(void)kill(getpid(), (int)byte);

	return NULL;
}

static void
watch_start(ClawtMcpRelayChild *self)
{
	struct sigaction action;
	gsize i;

	self->wake[0] = self->wake[1] = -1;

	/* Somebody else's watch, in a process running two at once. */
	if (signal_fd >= 0 ||
	    !g_unix_open_pipe(self->wake, FD_CLOEXEC, NULL))
		return;

	signal_fd = self->wake[1];
	self->watcher = g_thread_new("relay-signals", watch_signals, self);

	memset(&action, 0, sizeof action);
	action.sa_handler = on_signal;
	action.sa_flags = SA_RESTART;
	(void)sigemptyset(&action.sa_mask);

	for (i = 0; i < G_N_ELEMENTS(watched_signals); i++) {
		/* One the relay was told to ignore (nohup) stays ignored. */
		if (sigaction(watched_signals[i], NULL, &self->before[i]) != 0 ||
		    self->before[i].sa_handler == SIG_IGN)
			continue;

		self->watching[i] =
			sigaction(watched_signals[i], &action, NULL) == 0;
	}
}

static void
watch_stop(ClawtMcpRelayChild *self)
{
	guint8 byte = 0;
	gsize i;

	if (self->watcher == NULL)
		return;

	for (i = 0; i < G_N_ELEMENTS(watched_signals); i++)
		if (self->watching[i])
			(void)sigaction(watched_signals[i], &self->before[i], NULL);

	/* After any signal already in the pipe, which still ends the relay. */
	while (write(self->wake[1], &byte, 1) < 0 && errno == EINTR)
		;

	g_thread_join(self->watcher);
	signal_fd = -1;
	close(self->wake[0]);
	close(self->wake[1]);
}

ClawtMcpRelayChild *
clawt_mcp_relay_child_spawn(
	GStrv           argv,
	GStrv           envp,
	GOutputStream **to_child,
	GInputStream  **from_child,
	GError        **error
){
	ClawtMcpRelayChild *self;
	g_auto(GStrv) environment = g_get_environ();
	gint in = -1;
	gint out = -1;
	GPid pid = 0;
	gsize i;

	g_return_val_if_fail(argv != NULL && argv[0] != NULL, NULL);

	/*
	 * Added to the inherited environment rather than replacing it.  The
	 * server still needs PATH, HOME and the rest to run at all, and the
	 * one variable being added here is the whole point of the relay.
	 *
	 * It is set on the child alone.  Putting it in the agent's .mcp.json
	 * would leave it in a file the agent reads; putting it on this
	 * process's own environment would leave it in /proc for anything
	 * that thought to look.
	 */
	for (i = 0; envp != NULL && envp[i] != NULL; i++) {
		g_auto(GStrv) pair = g_strsplit(envp[i], "=", 2);

		if (pair[0] != NULL && pair[1] != NULL)
			environment = g_environ_setenv(environment, pair[0], pair[1],
			                               TRUE);
	}

	/*
	 * The child's stderr is inherited rather than piped.  It carries ssh's
	 * own diagnostics -- a refused connection, an unreachable host, a
	 * changed host key -- and those are the messages somebody debugging
	 * this needs to see, in the place they are already looking.
	 */
	if (!g_spawn_async_with_pipes(NULL, argv, environment,
	                              G_SPAWN_SEARCH_PATH |
	                              G_SPAWN_DO_NOT_REAP_CHILD,
	                              child_setup,
	                              GINT_TO_POINTER((gint)getpid()),
	                              &pid, &in, &out, NULL, error))
		return NULL;

	(void)fcntl(in, F_SETFD, FD_CLOEXEC);
	(void)fcntl(out, F_SETFD, FD_CLOEXEC);

	self = g_new0(ClawtMcpRelayChild, 1);
	self->pid = pid;
	g_mutex_init(&self->lock);
	watch_start(self);

	*to_child = g_unix_output_stream_new(in, TRUE);
	*from_child = g_unix_input_stream_new(out, TRUE);

	return self;
}

void
clawt_mcp_relay_child_end(ClawtMcpRelayChild *self)
{
	g_return_if_fail(self != NULL);

	end_group(self, -1);
	watch_stop(self);
	g_mutex_clear(&self->lock);
	g_free(self);
}
