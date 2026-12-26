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
 *
 * One that made a session of its own is out of the group's reach, and once
 * its parent has gone it is init's.  Most of those are meant to stay: an
 * ssh master the operator's terminal goes through, a helper two programs
 * talk to.  The one that is not is the one that still has the credential
 * this relay gave its server, and only that is ended: the relay is given
 * the server's orphans where the kernel offers it, and reads each one's
 * environment.  What it cannot read it leaves alone, and says so.
 */

#include "clawtilla.h"
#include "clawt-descriptors.h"
#include "mcp/clawt-mcp-relay-child-private.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/prctl.h>
#include <sys/syscall.h>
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

/* How often a long relay looks for the dead it has been handed. */
#define REAP_EVERY_MSEC (30 * 1000)

/* Looks, a poll apart, for what survived or was made during the kill. */
#define KILL_PASSES 30

static const gint watched_signals[] = { SIGTERM, SIGINT, SIGHUP };

struct _ClawtMcpRelayChild {
	/*
	 * The server, leading its own session and group.  It is not reaped
	 * until the group is ended: unreaped, its pid -- which is the group's
	 * id -- cannot become somebody else's.
	 */
	GPid              pid;
	gboolean          reaped;
	gboolean          group_gone;   /* and its id may be anybody's */
	gboolean          ended;

	/*
	 * An ssh is ended by itself.  What else is in its group can be the
	 * ProxyCommand of a master it left behind, with other people's
	 * sessions on it; one that serves only this ssh ends when it does.
	 */
	gboolean          alone;
	GMutex            lock;

	/*
	 * Whether this process is given its descendants' orphans because of
	 * this server, and the children it had already, which are not its.
	 * Only for a server given a credential, `NAME=value` in @mark.
	 */
	gboolean          adopting;
	gchar            *mark;
	GArray           *others;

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
	(void)signal(SIGCHLD, SIG_DFL);
	clawt_descriptors_restore();
}

/* One process, as /proc has it. */
typedef struct {
	pid_t pid;
	pid_t parent;
	pid_t group;
	pid_t session;
	guint64 started;    /* with the pid, this one and no other */
	gchar state;
	gchar name[32];
	gboolean ssh;       /* it, its session's leader or an ancestor is one */
} Process;

static gboolean
read_process(pid_t pid, Process *out)
{
	g_autofree gchar *path = g_strdup_printf("/proc/%d/stat", (gint)pid);
	g_autofree gchar *text = NULL;
	const gchar *begin;
	gchar *rest;
	gint parent;
	gint group;
	gint session;

	/* The name is in brackets and may hold any byte, these included. */
	if (!g_file_get_contents(path, &text, NULL, NULL) ||
	    (begin = strchr(text, '(')) == NULL ||
	    (rest = strrchr(text, ')')) == NULL || rest < begin ||
	    sscanf(rest + 1, " %c %d %d %d %*d %*d %*u %*u %*u %*u %*u %*u "
	           "%*u %*d %*d %*d %*d %*d %*d %" G_GUINT64_FORMAT,
	           &out->state, &parent, &group, &session, &out->started) != 5)
		return FALSE;

	*rest = '\0';
	g_strlcpy(out->name, begin + 1, sizeof out->name);
	out->ssh = FALSE;
	out->pid = pid;
	out->parent = (pid_t)parent;
	out->group = (pid_t)group;
	out->session = (pid_t)session;

	return TRUE;
}

/* Every process there is; empty where there is no /proc to read. */
static GArray *
read_processes(void)
{
	GArray *all = g_array_new(FALSE, FALSE, sizeof(Process));
	g_autoptr(GDir) dir = g_dir_open("/proc", 0, NULL);
	const gchar *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL) {
		guint64 pid = 0;
		Process one;

		if (g_ascii_string_to_unsigned(name, 10, 1, G_MAXINT, &pid, NULL) &&
		    read_process((pid_t)pid, &one))
			g_array_append_val(all, one);
	}

	return all;
}

static gboolean
has_pid(const GArray *pids, pid_t pid)
{
	guint i;

	for (i = 0; i < pids->len; i++)
		if (g_array_index(pids, pid_t, i) == pid)
			return TRUE;

	return FALSE;
}

static const Process *
find_process(const GArray *all, pid_t pid)
{
	guint i;

	for (i = 0; i < all->len; i++)
		if (g_array_index(all, Process, i).pid == pid)
			return &g_array_index(all, Process, i);

	return NULL;
}

/* Whether @one is an ssh, or was started by one or in its session. */
static gboolean
belongs_to_ssh(const GArray *all, const Process *one)
{
	pid_t here = getpid();
	guint steps;

	/* The list is not of one moment, so a circle in it is possible. */
	for (steps = 0; one != NULL && one->pid != here && steps < 64; steps++) {
		const Process *leader = find_process(all, one->session);

		if (g_str_equal(one->name, "ssh") ||
		    (leader != NULL && g_str_equal(leader->name, "ssh")))
			return TRUE;

		one = find_process(all, one->parent);
	}

	return FALSE;
}

/*
 * What the server left the group with: everything below this process that
 * came of the server and is not in its group.  The relay's own children
 * share its session, which nothing of the server's does.
 */
static GArray *
find_strays(ClawtMcpRelayChild *self)
{
	GArray *strays = g_array_new(FALSE, FALSE, sizeof(Process));
	g_autoptr(GArray) all = NULL;
	g_autoptr(GArray) below = NULL;
	pid_t here = getpid();
	pid_t session = getsid(0);
	gboolean more = TRUE;

	if (!self->adopting)
		return strays;

	all = read_processes();
	below = g_array_new(FALSE, FALSE, sizeof(pid_t));

	while (more) {
		guint i;

		more = FALSE;

		for (i = 0; i < all->len; i++) {
			const Process *one = &g_array_index(all, Process, i);

			if (one->pid == here || has_pid(below, one->pid))
				continue;

			if (one->parent == here
			    ? (one->session == session ||
			       has_pid(self->others, one->pid))
			    : !has_pid(below, one->parent))
				continue;

			g_array_append_val(below, one->pid);
			more = TRUE;

			if (one->group != self->pid && one->pid != self->pid) {
				Process stray = *one;

				stray.ssh = belongs_to_ssh(all, one);
				g_array_append_val(strays, stray);
			} else if (one->pid != self->pid && one->state == 'Z' &&
			         one->parent == here) {
				(void)waitpid(one->pid, NULL, WNOHANG);
			}
		}
	}

	return strays;
}

typedef enum {
	STRAY_LEAVE,        /* somebody else's, for all that is known */
	STRAY_HOLDS,        /* it has the credential */
	STRAY_UNREADABLE    /* nobody can say, so it is left too */
} StrayKind;

/*
 * What becomes of @stray.  An ssh is left whatever it holds: one that went
 * into the background is a master, and other people's sessions run over it.
 * So is what an ssh started: without its ProxyCommand the master ends too.
 */
static StrayKind
judge_stray(ClawtMcpRelayChild *self, const Process *stray)
{
	g_autofree gchar *path = NULL;
	gchar *text = NULL;
	gsize length = 0;
	gsize at;
	StrayKind kind = STRAY_LEAVE;

	if (self->mark == NULL || stray->ssh)
		return STRAY_LEAVE;

	path = g_strdup_printf("/proc/%d/environ", (gint)stray->pid);

	/* One that has ended in the meantime has nothing to say either. */
	if (!g_file_get_contents(path, &text, &length, NULL))
		return kill(stray->pid, 0) != 0 && errno == ESRCH
			? STRAY_LEAVE : STRAY_UNREADABLE;

	/* Terminated by GLib past its end, so the last one is a string too. */
	for (at = 0; at < length; at += strlen(text + at) + 1)
		if (g_str_equal(text + at, self->mark)) {
			kind = STRAY_HOLDS;
			break;
		}

	memset((void *volatile)text, 0, length);
	g_free(text);

	return kind;
}

/*
 * Signals @stray, and not whatever has been given its number since it was
 * looked at: the descriptor names the process, and it is asked again who
 * that is before anything is sent.
 */
static void
signal_stray(ClawtMcpRelayChild *self, const Process *stray, gint number)
{
#if defined(__linux__) && defined(SYS_pidfd_open) && \
    defined(SYS_pidfd_send_signal)
	gint fd = (gint)syscall(SYS_pidfd_open, stray->pid, 0);
	Process now;

	if (fd < 0)
		return;

	if (read_process(stray->pid, &now) && now.started == stray->started &&
	    judge_stray(self, stray) == STRAY_HOLDS)
		(void)syscall(SYS_pidfd_send_signal, fd, number, NULL, 0);

	close(fd);
#else
	(void)self;
	(void)stray;
	(void)number;
#endif
}

/*
 * Goes through the strays: the dead that are this process's to reap are
 * reaped, and those that hold the credential are sent @number, a SIGTERM
 * once each.  @number 0 only reaps.  Returns how many of them are running.
 */
static guint
end_strays(ClawtMcpRelayChild *self, gint number, GArray *told)
{
	g_autoptr(GArray) strays = find_strays(self);
	guint running = 0;
	guint i;

	for (i = 0; i < strays->len; i++) {
		const Process *one = &g_array_index(strays, Process, i);

		if (one->state == 'Z' || one->state == 'X') {
			if (one->parent == getpid())
				(void)waitpid(one->pid, NULL, WNOHANG);

			continue;
		}

		if (number == 0 || judge_stray(self, one) != STRAY_HOLDS)
			continue;

		running++;

		if (number == SIGKILL) {
			signal_stray(self, one, number);
		} else if (!has_pid(told, one->pid)) {
			signal_stray(self, one, number);
			g_array_append_val(told, one->pid);
		}
	}

	return running;
}

/* Names what was left running because nobody could say what it holds. */
static void
report_strays(ClawtMcpRelayChild *self)
{
	g_autoptr(GArray) strays = find_strays(self);
	guint i;

	for (i = 0; i < strays->len; i++) {
		const Process *one = &g_array_index(strays, Process, i);

		if (one->state == 'Z' || one->state == 'X' ||
		    judge_stray(self, one) != STRAY_UNREADABLE)
			continue;

		/* The name is the program's own to choose. */
		{
			g_autofree gchar *name = g_strescape(one->name, NULL);

			g_printerr("clawtilla: relay: left process %d (%s) running: "
			           "the tool server started it, and whether it holds "
			           "the connector's credential cannot be read\n",
			           (gint)one->pid, name);
		}
	}
}

/*
 * A relay started with SIGCHLD ignored, which it inherits, has its dead
 * reaped by the kernel.  The server's pid is the group's id and is only
 * ours while the server is unreaped, so that has to be left to us.
 */
static void
keep_the_dead(void)
{
	struct sigaction now;

	if (sigaction(SIGCHLD, NULL, &now) == 0 &&
	    (now.sa_handler == SIG_IGN || (now.sa_flags & SA_NOCLDWAIT) != 0))
		(void)signal(SIGCHLD, SIG_DFL);
}

/* Before the server is started: from here its orphans come to us. */
static void
adopt_start(ClawtMcpRelayChild *self)
{
	self->others = g_array_new(FALSE, FALSE, sizeof(pid_t));

	if (self->mark == NULL)
		return;

#if defined(__linux__) && defined(PR_SET_CHILD_SUBREAPER) && \
    defined(SYS_pidfd_open)
	{
		g_autoptr(GArray) all = NULL;
		gint already = 0;
		guint i;

		/* Somebody else's arrangement, whose orphans are not ours. */
		if (prctl(PR_GET_CHILD_SUBREAPER, &already) != 0 || already != 0)
			return;

		all = read_processes();

		for (i = 0; i < all->len; i++) {
			const Process *one = &g_array_index(all, Process, i);

			if (one->parent == getpid())
				g_array_append_val(self->others, one->pid);
		}

		/* With nothing to find them by, they are better off as init's. */
		self->adopting = all->len > 0 &&
			prctl(PR_SET_CHILD_SUBREAPER, 1) == 0;
	}
#endif
}

static void
adopt_stop(ClawtMcpRelayChild *self)
{
#if defined(__linux__) && defined(PR_SET_CHILD_SUBREAPER)
	if (self->adopting)
		(void)prctl(PR_SET_CHILD_SUBREAPER, 0);
#endif

	self->adopting = FALSE;
	g_clear_pointer(&self->others, g_array_unref);

	if (self->mark != NULL)
		memset((void *volatile)self->mark, 0, strlen(self->mark));

	g_clear_pointer(&self->mark, g_free);
}

/* Whether the leader has ended.  It is left to be reaped. */
static gboolean
leader_is_dead(ClawtMcpRelayChild *self)
{
	siginfo_t info;

	memset(&info, 0, sizeof info);

	if (waitid(P_PID, (id_t)self->pid, &info,
	           WEXITED | WNOHANG | WNOWAIT) != 0)
		return errno != EINTR;

	return info.si_pid != 0;
}

static void
reap_leader(ClawtMcpRelayChild *self)
{
	while (waitpid(self->pid, NULL, 0) < 0 && errno == EINTR)
		;
}

/*
 * Whether anything of the group is still running.
 *
 * The leader is reaped only when nothing else is, and with that the
 * group's id is anybody's: a process started a moment later can be given
 * it and lead a group of its own.  So from there it is @group_gone, and
 * the number is not used again, to ask or to signal.
 */
static gboolean
group_is_alive(ClawtMcpRelayChild *self)
{
	g_autoptr(GArray) all = NULL;
	gboolean running = FALSE;
	guint i;

	if (self->group_gone)
		return FALSE;

	if (!self->reaped && !leader_is_dead(self))
		return TRUE;

	if (self->alone) {
		reap_leader(self);
		self->reaped = TRUE;
		self->group_gone = TRUE;
		return FALSE;
	}

	all = read_processes();

	for (i = 0; i < all->len; i++) {
		const Process *one = &g_array_index(all, Process, i);

		if (one->group != self->pid || one->pid == self->pid)
			continue;

		if (one->state != 'Z' && one->state != 'X')
			running = TRUE;
		else if (one->parent == getpid())
			(void)waitpid(one->pid, NULL, WNOHANG);
	}

	if (running)
		return TRUE;

	if (all->len > 0) {
		/* One forked while the list was read, and is not in it. */
		if (!self->reaped)
			(void)kill(-self->pid, SIGKILL);
	} else {
		/*
		 * Nothing to read them from: the leader is reaped first, since
		 * dead it still answers for the group, and what is left of it
		 * holds the id meanwhile.
		 */
		if (!self->reaped)
			reap_leader(self);

		self->reaped = TRUE;

		if (kill(-self->pid, 0) == 0)
			return TRUE;
	}

	self->group_gone = TRUE;

	if (!self->reaped)
		reap_leader(self);

	self->reaped = TRUE;

	return FALSE;
}

/*
 * SIGTERM to all of it, then SIGKILL to what is left.  @hurry, when it is
 * a descriptor, is where another signal to the relay shortens the wait.
 */
static void
end_group(ClawtMcpRelayChild *self, gint hurry)
{
	g_autoptr(GArray) told = g_array_new(FALSE, FALSE, sizeof(pid_t));
	gint64 deadline;
	guint pass;

	g_mutex_lock(&self->lock);

	if (self->ended) {
		g_mutex_unlock(&self->lock);
		return;
	}

	/* Before anything is reaped, while the id is surely ours. */
	(void)kill(self->alone ? self->pid : -self->pid, SIGTERM);
	(void)end_strays(self, SIGTERM, told);
	deadline = g_get_monotonic_time() + END_GRACE_USEC;

	/*
	 * The group first: only when it has gone are all its orphans here.
	 * The strays may take longer, and its id is not waited on for them.
	 */
	while (group_is_alive(self) || end_strays(self, SIGTERM, told) > 0) {
		struct pollfd wait = { hurry, POLLIN, 0 };
		guint8 byte;

		if (g_get_monotonic_time() >= deadline) {
			if (!self->group_gone)
				(void)kill(self->alone ? self->pid : -self->pid, SIGKILL);

			break;
		}

		if (poll(&wait, hurry >= 0 ? 1 : 0, END_POLL_MSEC) > 0 &&
		    read(hurry, &byte, 1) == 1)
			deadline = MIN(deadline,
			               g_get_monotonic_time() + END_HURRY_USEC);
	}

	/*
	 * Killed is not dead yet: on a busy machine the leader's children run
	 * for a moment after it, and its pid is kept until they do not.
	 */
	for (pass = 0; pass < KILL_PASSES && group_is_alive(self); pass++)
		g_usleep(END_POLL_MSEC * 1000);

	if (!self->reaped)
		reap_leader(self);

	self->reaped = TRUE;
	self->group_gone = TRUE;

	/* What is still there; nothing, when the wait above ran out of it. */
	for (pass = 0; pass < KILL_PASSES; pass++) {
		if (end_strays(self, SIGKILL, told) == 0)
			break;

		g_usleep(END_POLL_MSEC * 1000);
	}

	report_strays(self);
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

	for (;;) {
		struct pollfd wait = { self->wake[0], POLLIN, 0 };
		gint ready = poll(&wait, 1, self->adopting ? REAP_EVERY_MSEC : -1);

		/* A server that sheds processes all day hands us their dead. */
		if (ready == 0) {
			g_mutex_lock(&self->lock);

			if (!self->ended)
				(void)end_strays(self, 0, NULL);

			g_mutex_unlock(&self->lock);
			continue;
		}

		if (ready < 0 && errno == EINTR)
			continue;

		if (read(self->wake[0], &byte, 1) >= 0 || errno != EINTR)
			break;
	}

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
	const gchar    *credential,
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
	self = g_new0(ClawtMcpRelayChild, 1);

	{
		g_autofree gchar *program = g_path_get_basename(argv[0]);

		self->alone = g_str_equal(program, "ssh");
	}

	/*
	 * What a process that still has the credential has in its environment.
	 * Not for an ssh: everything it leaves behind may be a master's.
	 */
	if (credential != NULL && !self->alone) {
		const gchar *value = g_environ_getenv(envp, credential);

		if (value != NULL && *value != '\0')
			self->mark = g_strconcat(credential, "=", value, NULL);
	}

	keep_the_dead();
	adopt_start(self);

	if (!g_spawn_async_with_pipes(NULL, argv, environment,
	                              G_SPAWN_SEARCH_PATH |
	                              G_SPAWN_DO_NOT_REAP_CHILD,
	                              child_setup,
	                              GINT_TO_POINTER((gint)getpid()),
	                              &pid, &in, &out, NULL, error)) {
		adopt_stop(self);
		g_free(self);
		return NULL;
	}

	(void)fcntl(in, F_SETFD, FD_CLOEXEC);
	(void)fcntl(out, F_SETFD, FD_CLOEXEC);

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
	adopt_stop(self);
	g_mutex_clear(&self->lock);
	g_free(self);
}
