/*
 * clawt-secret-ref.c - A reference to a secret, never the secret itself
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "config/clawt-secret-ref.h"
#include "config/clawt-secret-ref-private.h"
#include "clawt-descriptors.h"

#include <yaml-glib.h>
#include <string.h>
#include <glib-unix.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <sys/pidfd.h>
#include <sys/wait.h>

/* No secret is larger: past this a file or a command is refused. */
#define CLAWT_SECRET_MAX_BYTES (64 * 1024)

struct _ClawtSecretRef {
    ClawtSecretBackend  backend;
    gchar              *locator;
};

G_DEFINE_BOXED_TYPE(ClawtSecretRef, clawt_secret_ref,
                    clawt_secret_ref_copy, clawt_secret_ref_free)

ClawtSecretRef *
clawt_secret_ref_new(ClawtSecretBackend backend, const gchar *locator)
{
    ClawtSecretRef *self;

    g_return_val_if_fail(locator != NULL, NULL);

    self = g_new0(ClawtSecretRef, 1);
    self->backend = backend;
    self->locator = g_strdup(locator);

    return self;
}

ClawtSecretRef *
clawt_secret_ref_copy(ClawtSecretRef *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return clawt_secret_ref_new(self->backend, self->locator);
}

void
clawt_secret_ref_free(ClawtSecretRef *self)
{
    if (self == NULL)
        return;

    /*
     * The locator is not itself secret -- it is a path or a variable name --
     * but zeroing costs nothing and keeps the habit for the one place it
     * would matter if this type ever grew a cached value.
     */
    if (self->locator != NULL)
        memset(self->locator, 0, strlen(self->locator));

    g_free(self->locator);
    g_free(self);
}

ClawtSecretBackend
clawt_secret_ref_get_backend(ClawtSecretRef *self)
{
    g_return_val_if_fail(self != NULL, CLAWT_SECRET_BACKEND_FILE);

    return self->backend;
}

const gchar *
clawt_secret_ref_get_locator(ClawtSecretRef *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return self->locator;
}

ClawtSecretRef *
clawt_secret_ref_parse(gpointer             spec,
                       ClawtSecretBackend   default_backend,
                       GError             **error)
{
    YamlNode *node = spec;
    YamlMapping *mapping;
    GList *members;
    GList *l;

    g_return_val_if_fail(node != NULL, NULL);

    /*
     * A bare string uses the default backend.  It exists so the common case
     * -- a file in the configured secrets directory -- does not need the
     * mapping form for every credential.
     */
    if (yaml_node_get_node_type(node) == YAML_NODE_SCALAR) {
        const gchar *value = yaml_node_get_string(node);

        if (value == NULL || *value == '\0') {
            g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_SECRET,
                                "secret reference is empty");
            return NULL;
        }

        return clawt_secret_ref_new(default_backend, value);
    }

    if (yaml_node_get_node_type(node) != YAML_NODE_MAPPING) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_SECRET,
                            "secret reference must be a string or a "
                            "one-key mapping such as {env: NAME}");
        return NULL;
    }

    mapping = yaml_node_get_mapping(node);
    members = yaml_mapping_get_members(mapping);

    for (l = members; l != NULL; l = l->next) {
        const gchar *key = l->data;
        YamlNode *value_node = yaml_mapping_get_member(mapping, key);
        const gchar *value;
        gint backend = -1;

        if (!clawt_enum_from_nick(CLAWT_TYPE_SECRET_BACKEND, key, &backend))
            continue;

        value = yaml_node_get_string(value_node);
        if (value == NULL || *value == '\0') {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_SECRET,
                        "secret reference '%s' has no value", key);
            g_list_free(members);
            return NULL;
        }

        g_list_free(members);
        return clawt_secret_ref_new((ClawtSecretBackend)backend, value);
    }

    g_list_free(members);

    g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_SECRET,
                        "secret reference names no known backend; "
                        "expected one of file, env or command");
    return NULL;
}

/*
 * A whole file of at most %CLAWT_SECRET_MAX_BYTES.  Not
 * g_file_get_contents(), which reads all there is: a reference that
 * names a log, or /dev/zero, took the daemon's memory with it.
 */
static gboolean
read_bounded(const gchar *path, gchar **contents, gsize *length,
             GError **error)
{
	g_autofree gchar *buffer = g_malloc0(CLAWT_SECRET_MAX_BYTES + 2);
	gsize got = 0;
	gint saved = 0;
	gint fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		saved = errno;

	while (fd >= 0 && got <= CLAWT_SECRET_MAX_BYTES) {
		gssize n = read(fd, buffer + got, CLAWT_SECRET_MAX_BYTES + 1 - got);

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			saved = errno;
		if (n <= 0)
			break;
		got += (gsize)n;
	}
	if (fd >= 0)
		(void)close(fd);

	if (saved != 0) {
		memset(buffer, 0, got);
		g_set_error_literal(error, G_FILE_ERROR,
		                    g_file_error_from_errno(saved),
		                    g_strerror(saved));
		return FALSE;
	}
	if (got > CLAWT_SECRET_MAX_BYTES) {
		memset(buffer, 0, got);
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_SECRET,
		            "it is larger than %d KiB, which no secret is",
		            CLAWT_SECRET_MAX_BYTES / 1024);
		return FALSE;
	}

	*contents = g_steal_pointer(&buffer);
	*length = got;
	return TRUE;
}

/*
 * Reads a file, trimming exactly one trailing newline.
 *
 * Trimming matters: `echo secret > file` is how everybody creates these, and
 * a token with a newline on the end fails authentication in a way that looks
 * like a wrong token rather than a wrong file.
 */
static gchar *
resolve_file(const gchar *locator, const gchar *base_dir, GError **error)
{
    g_autofree gchar *path = NULL;
    g_autofree gchar *contents = NULL;
    gsize length = 0;
    gchar *secret;

    if (g_path_is_absolute(locator) || locator[0] == '~')
        path = clawt_expand_path(locator);
    else if (base_dir != NULL)
        path = g_build_filename(base_dir, locator, NULL);
    else
        path = g_strdup(locator);

    if (!read_bounded(path, &contents, &length, error)) {
        g_prefix_error(error, "secret file %s: ", path);
        return NULL;
    }

    while (length > 0 &&
           (contents[length - 1] == '\n' || contents[length - 1] == '\r'))
        length--;

    /*
     * An empty file is no secret, as an empty variable and a command that
     * printed nothing are none: taken for one, the message went out with
     * no credential, or a signature was checked against "".
     */
    secret = g_strndup(contents, length);
    memset(contents, 0, length);
    if (*secret == '\0') {
        g_free(secret);
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_SECRET,
                    "secret file %s is empty", path);
        return NULL;
    }

    return secret;
}

static gchar *
resolve_env(const gchar *locator, GError **error)
{
    const gchar *value = g_getenv(locator);

    if (value == NULL || *value == '\0') {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_SECRET,
                    "environment variable %s is not set", locator);
        return NULL;
    }

    return g_strdup(value);
}

/*
 * How long a timed-out command may take to be reaped after its SIGKILL.
 * SIGKILL cannot be caught, but it is acted on only when the process next
 * leaves the kernel: one in uninterruptible sleep -- a hung NFS or FUSE
 * mount, a wedged socket on one -- is not reaped until that wait ends,
 * which may be never.  The deadline exists so that such a command cannot
 * hang startup, so the reap is bounded too.
 */
#define CLAWT_SECRET_COMMAND_REAP_GRACE_SECONDS (2)

/*
 * Test only (clawt-secret-ref-private.h): when set, a timed-out command is
 * not killed, so the reap grace runs out exactly as it would for a child
 * the kernel cannot kill yet.
 */
static gint spare_on_timeout = 0;

/*
 * The state of one command resolution.  Everything that can hold a
 * descriptor -- the stdout pipe and its source, the command's pidfd and
 * its source (or the fallback's child watch), and the deadline -- is
 * attached to the private context that owns this or held here, so the
 * calling thread releases all of it before resolve_command() returns.
 *
 * @exited and @reaped are different on purpose.  With a pidfd the command
 * is seen to exit (status recorded, zombie left in place) long before it
 * is reaped, and only a reaped pid -- one whose number the kernel may give
 * to somebody else -- is unsafe to signal.  On the child-watch fallback
 * the two happen together.
 */
typedef struct {
	GMainContext *context;
	GPid          pid;
	gint          pidfd;
	gint          stdout_fd;
	GSource      *stdout_source;
	GSource      *exit_source;
	GSource      *grace_source;
	GString      *output;
	gint          wait_status;
	gboolean      exited;
	gboolean      reaped;
	gboolean      timed_out;
	gboolean      grace_expired;
	gboolean      too_large;
	gint          read_errno;
} CommandWait;

/* Test only: where command_signal() records what it sent, or NULL. */
static GArray *kill_records = NULL;

/* Test only: behave as though pidfd_open(2) failed with ENOSYS. */
static gint force_no_pidfd = 0;

void
clawt_secret_ref_test_set_spare_on_timeout(gboolean spare)
{
	g_atomic_int_set(&spare_on_timeout, spare ? 1 : 0);
}

void
clawt_secret_ref_test_record_kills(GArray *records)
{
	g_atomic_pointer_set(&kill_records, records);
}

void
clawt_secret_ref_test_set_no_pidfd(gboolean no_pidfd)
{
	g_atomic_int_set(&force_no_pidfd, no_pidfd ? 1 : 0);
}

/**
 * command_signal:
 * @wait: the resolution the command belongs to
 * @target: what to SIGKILL: the command's pid, or its negation for its group
 *
 * Send one SIGKILL, and note it for the test seam if that is recording.
 */
static void
command_signal(CommandWait *wait, gint target)
{
	GArray *records;

	(void)kill((pid_t)target, SIGKILL);

	records = g_atomic_pointer_get(&kill_records);
	if (records != NULL) {
		ClawtSecretKillRecord record;

		record.target = target;
		record.reaped = wait->reaped;
		g_array_append_val(records, record);
	}
}

/**
 * command_child_setup:
 * @user_data: unused
 *
 * Isolate the command and its children for deadline cleanup. Only
 * async-signal-safe operations are permitted between fork and exec.
 */
static void
command_child_setup(gpointer user_data)
{
	(void)user_data;
	clawt_descriptors_restore();
	if (setpgid(0, 0) != 0)
		_exit(127);
}

/**
 * command_close_stdout:
 * @wait: the resolution whose stdout pipe is finished with
 *
 * Detach the stdout source and close the read end.  Safe to call twice.
 */
static void
command_close_stdout(CommandWait *wait)
{
	if (wait->stdout_source != NULL) {
		g_source_destroy(wait->stdout_source);
		g_clear_pointer(&wait->stdout_source, g_source_unref);
	}
	if (wait->stdout_fd >= 0) {
		(void)close(wait->stdout_fd);
		wait->stdout_fd = -1;
	}
}

static void command_kill(CommandWait *wait);

/**
 * on_command_stdout:
 * @fd: the non-blocking read end of the command's stdout
 * @condition: what the poll saw
 * @user_data: the #CommandWait
 *
 * Drain whatever is readable.  End of file closes the pipe here, on the
 * calling thread, so no descriptor outlives the resolution.
 *
 * Returns: %G_SOURCE_CONTINUE while the pipe is open
 */
static gboolean
on_command_stdout(gint fd, GIOCondition condition, gpointer user_data)
{
	CommandWait *wait = user_data;
	gchar buffer[4096];
	gssize n;

	(void)condition;
	for (;;) {
		n = read(fd, buffer, sizeof(buffer));
		if (n > 0) {
			/*
			 * Ended here, not measured at the end of file: a command
			 * that never stops printing has none, and took the daemon's
			 * memory until its deadline.
			 */
			if (wait->output->len + (gsize)n > CLAWT_SECRET_MAX_BYTES) {
				wait->too_large = TRUE;
				memset(buffer, 0, sizeof(buffer));
				command_kill(wait);
				return G_SOURCE_REMOVE;
			}
			g_string_append_len(wait->output, buffer, n);
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return G_SOURCE_CONTINUE;
		break;
	}

	/* End of file, or a read error worth reporting. */
	if (n < 0)
		wait->read_errno = errno;
	/* Destroying the dispatching source is safe; the context holds a ref. */
	command_close_stdout(wait);
	return G_SOURCE_REMOVE;
}

/**
 * command_status_from_siginfo:
 * @info: what waitid(2) reported for an exited command
 *
 * Returns: the same exit as a waitpid(2)-style status, for
 *   g_spawn_check_wait_status()
 */
static gint
command_status_from_siginfo(const siginfo_t *info)
{
	switch (info->si_code) {
	case CLD_EXITED:
		return W_EXITCODE(info->si_status, 0);
	case CLD_KILLED:
		return info->si_status;
	case CLD_DUMPED:
		return info->si_status | WCOREFLAG;
	default:
		/* Only WEXITED is asked for; anything else is not a success. */
		return W_EXITCODE(255, 0);
	}
}

/**
 * on_command_pidfd:
 * @fd: the command's pidfd
 * @condition: what the poll saw
 * @user_data: the #CommandWait
 *
 * The pidfd is readable: the command has exited.  Record how, without
 * reaping it.
 *
 * Returns: %G_SOURCE_REMOVE once the exit is recorded
 */
static gboolean
on_command_pidfd(gint fd, GIOCondition condition, gpointer user_data)
{
	CommandWait *wait = user_data;
	siginfo_t info;

	(void)condition;
	/*
	 * WNOWAIT: take the exit status but leave the zombie where it is.  An
	 * unreaped zombie keeps its pid, and with it the number of the process
	 * group it led, from being given to any other process -- so the
	 * deadline's kill(-pid) and kill(pid) are safe for as long as we have
	 * not reaped it, however long ago it exited.  That matters for a
	 * command whose leader exits at once while something that left the
	 * group holds stdout until the deadline (setsid sleep 4): reaped here,
	 * its now empty pgid would be free for the kernel to reuse, and the
	 * deadline would SIGKILL a stranger's group.  resolve_command() reaps
	 * it last, after every kill.
	 */
	memset(&info, 0, sizeof(info));
	if (waitid(P_PIDFD, (id_t)fd, &info, WEXITED | WNOHANG | WNOWAIT) != 0) {
		if (errno == EINTR)
			return G_SOURCE_CONTINUE;
		/*
		 * ECHILD: something else in the process reaped our child behind
		 * our back.  Its pid is no longer ours, so never signal it again,
		 * and do not treat whatever it printed as a credential.
		 */
		g_debug("secret command (pid %" G_PID_FORMAT ") was reaped by "
		        "someone else: %s", wait->pid, g_strerror(errno));
		wait->wait_status = W_EXITCODE(255, 0);
		wait->exited = TRUE;
		wait->reaped = TRUE;
		return G_SOURCE_REMOVE;
	}
	/* Readable but not yet waitable; poll again. */
	if (info.si_pid == 0)
		return G_SOURCE_CONTINUE;

	wait->wait_status = command_status_from_siginfo(&info);
	wait->exited = TRUE;
	/* The pidfd stays readable from now on; stop polling it, keep the fd. */
	return G_SOURCE_REMOVE;
}

/**
 * on_command_exited:
 * @pid: the command's process
 * @wait_status: its wait status
 * @user_data: the #CommandWait
 *
 * The fallback child watch has reaped the command, so its pid is no
 * longer ours to signal.
 */
static void
on_command_exited(GPid pid, gint wait_status, gpointer user_data)
{
	CommandWait *wait = user_data;

	wait->wait_status = wait_status;
	wait->exited = TRUE;
	wait->reaped = TRUE;
	g_spawn_close_pid(pid);
}

/**
 * command_note_no_pidfd:
 * @saved_errno: why pidfd_open(2) failed
 *
 * Say once, at debug, that commands are waited for the old way and what
 * that costs.
 */
static void
command_note_no_pidfd(gint saved_errno)
{
	static gsize noted = 0;

	if (g_once_init_enter(&noted)) {
		g_debug("pidfd_open: %s; secret commands are waited for with a "
		        "child watch, which cannot kill a background descendant "
		        "once the command itself has exited",
		        g_strerror(saved_errno));
		g_once_init_leave(&noted, 1);
	}
}

/**
 * on_command_reap_grace:
 * @user_data: the #CommandWait
 *
 * The killed command has not been reaped within
 * %CLAWT_SECRET_COMMAND_REAP_GRACE_SECONDS; stop waiting for it.
 *
 * Returns: %G_SOURCE_REMOVE
 */
static gboolean
on_command_reap_grace(gpointer user_data)
{
	CommandWait *wait = user_data;

	wait->grace_expired = TRUE;
	return G_SOURCE_REMOVE;
}

/**
 * command_kill:
 * @wait: the resolution to end
 *
 * SIGKILL the command's process group and the command itself, close stdout
 * rather than drain it (an escaped descendant may hold it open), and start
 * the reap grace on the private context.
 *
 * Neither signal is sent to a pid we have reaped.  With a pidfd that never
 * happens before this point -- the command is left a zombie until
 * resolve_command() has finished killing -- so the group is signalled even
 * when the command already exited, which is what kills a background
 * descendant such as the sleep in bash -c 'sleep 4 & exit 0'.  On the
 * child-watch fallback an exited command has been reaped, and its group
 * is then left alone: the fallback cannot kill a background descendant
 * once the leader is gone.  (GLib's watch without a pidfd reaps on its
 * worker thread before the callback marks it reaped here, so even that
 * leaves a narrow window; only a pre-5.3 kernel takes this path.)
 */
static void
command_kill(CommandWait *wait)
{
	/*
	 * The test hook leaves the command running, so the grace below runs out
	 * as it would for a child stuck in uninterruptible sleep.
	 */
	if (!g_atomic_int_get(&spare_on_timeout)) {
		/* Descendants first: the group number is ours until the reap. */
		if (!wait->reaped)
			command_signal(wait, -wait->pid);
		/*
		 * Then the command itself, in case it left the group.  An exited
		 * one is a zombie (or gone) and has nothing left to kill.
		 */
		if (!wait->exited)
			command_signal(wait, wait->pid);
	}
	command_close_stdout(wait);

	if (wait->grace_source == NULL) {
		wait->grace_source = g_timeout_source_new(0);
		g_source_set_ready_time(wait->grace_source, g_get_monotonic_time() +
			(gint64)CLAWT_SECRET_COMMAND_REAP_GRACE_SECONDS * G_USEC_PER_SEC);
		g_source_set_callback(wait->grace_source, on_command_reap_grace,
			wait, NULL);
		g_source_attach(wait->grace_source, wait->context);
	}
}

/**
 * on_command_timeout:
 * @user_data: the #CommandWait
 *
 * The deadline passed: kill the command and stop reading.  The direct child
 * is then reaped before resolve_command() returns -- unless it cannot be
 * reaped within the grace, see resolve_command().
 *
 * Returns: %G_SOURCE_REMOVE
 */
static gboolean
on_command_timeout(gpointer user_data)
{
	CommandWait *wait = user_data;

	wait->timed_out = TRUE;
	command_kill(wait);
	return G_SOURCE_REMOVE;
}

/**
 * on_abandoned_command_exited:
 * @pid: a command resolve_command() stopped waiting for
 * @wait_status: unused
 * @user_data: unused
 *
 * Reap, on the default main context, a command whose reap grace ran out.
 */
static void
on_abandoned_command_exited(GPid pid, gint wait_status, gpointer user_data)
{
	(void)wait_status;
	(void)user_data;
	g_spawn_close_pid(pid);
}

/*
 * Runs a command and takes its stdout.
 *
 * The timeout is the whole point of doing this the long way: `pass show ...`
 * against a locked keyring waits for a passphrase that will never come on a
 * daemon with no terminal, and without a bound it would hang startup rather
 * than failing.
 *
 * It is spawned with g_spawn rather than GSubprocess because GSubprocess
 * reaps on GLib's worker thread: its child-watch pidfd, and the last
 * reference to any task holding this call's private context, are dropped
 * there some time after the call returns.  Here the command's pidfd, the
 * pipe and the deadline are all sources on the private context, so every
 * descriptor the call opened is closed on the calling thread before it
 * returns.
 *
 * The command is watched through a pidfd of our own rather than a GLib
 * child watch, because a child watch reaps as soon as the command exits,
 * and the deadline may still have to signal the command's process group
 * after that (see on_command_pidfd() and command_kill()).  The command is
 * reaped here, last.  On a kernel without pidfd_open(2) a child watch is
 * used after all, with the cost command_kill() describes.
 *
 * One exception.  A command killed at its deadline is normally reaped at
 * once, but a process in uninterruptible sleep is not reaped until that
 * sleep ends.  After %CLAWT_SECRET_COMMAND_REAP_GRACE_SECONDS this stops
 * waiting -- the timeout must still bound startup -- closes its pidfd, and
 * hands the pid to a child watch on the global default context, which
 * reaps it whenever the kernel lets it go.  Until then that watch owns a
 * pidfd of its own for the command.
 */
static gchar *
resolve_command(const gchar *locator,
                guint        timeout_seconds,
                gboolean    *unanswered,
                GError     **error)
{
	g_autoptr(GMainContext) context = NULL;
	g_autoptr(GSource) timeout_source = NULL;
	g_autoptr(GString) output = NULL;
	g_auto(GStrv) argv = NULL;
	g_autoptr(GError) spawn_error = NULL;
	CommandWait wait;
	gsize length;

	if (!g_shell_parse_argv(locator, NULL, &argv, error)) {
		g_prefix_error(error, "secret command is not parseable: ");
		return NULL;
	}

	/*
	 * The same spawn GSubprocess made for us before: stdin from /dev/null,
	 * so a command that prompts reads end of file instead of the daemon's
	 * stdin; stderr silenced; PATH searched; and the pipe's read end
	 * close-on-exec, so no other child inherits it.
	 */
	wait.context = NULL;
	wait.pid = 0;
	wait.pidfd = -1;
	wait.stdout_fd = -1;
	if (!g_spawn_async_with_pipes_and_fds(NULL, (const gchar * const *)argv,
			NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD |
			G_SPAWN_STDERR_TO_DEV_NULL |
			G_SPAWN_CLOEXEC_PIPES, command_child_setup, NULL,
			-1, -1, -1, NULL, NULL, 0,
			&wait.pid, NULL, &wait.stdout_fd, NULL, &spawn_error)) {
		g_propagate_prefixed_error(error, g_steal_pointer(&spawn_error),
			"secret command failed to start: ");
		return NULL;
	}

	output = g_string_new(NULL);
	wait.output = output;
	wait.stdout_source = NULL;
	wait.exit_source = NULL;
	wait.grace_source = NULL;
	wait.wait_status = 0;
	wait.exited = FALSE;
	wait.reaped = FALSE;
	wait.timed_out = FALSE;
	wait.grace_expired = FALSE;
	wait.too_large = FALSE;
	wait.read_errno = 0;

	/*
	 * A private context, so nothing else the caller has attached runs while
	 * we wait -- the daemon may be inside a callback of the default one.
	 */
	context = g_main_context_new();
	wait.context = context;
	g_main_context_push_thread_default(context);

	/*
	 * Watch for the exit first: the stdout failure below already kills, and
	 * a kill must know whether the command can still be signalled.  The
	 * pid cannot have been reused yet -- nothing has reaped it -- so the
	 * pidfd is for our command.  pidfd_open() descriptors are close-on-exec.
	 */
	if (g_atomic_int_get(&force_no_pidfd)) {
		errno = ENOSYS;
		wait.pidfd = -1;
	} else {
		wait.pidfd = pidfd_open(wait.pid, 0);
	}
	if (wait.pidfd >= 0) {
		wait.exit_source = g_unix_fd_source_new(wait.pidfd, G_IO_IN);
		g_source_set_callback(wait.exit_source,
			G_SOURCE_FUNC(on_command_pidfd), &wait, NULL);
	} else {
		command_note_no_pidfd(errno);
		wait.exit_source = g_child_watch_source_new(wait.pid);
		g_source_set_callback(wait.exit_source,
			G_SOURCE_FUNC(on_command_exited), &wait, NULL);
	}
	g_source_attach(wait.exit_source, context);

	if (!g_unix_set_fd_nonblocking(wait.stdout_fd, TRUE, NULL)) {
		/* A blocking read would ignore the deadline; never risk it. */
		wait.read_errno = errno != 0 ? errno : EIO;
		command_kill(&wait);
	} else {
		wait.stdout_source = g_unix_fd_source_new(wait.stdout_fd,
			G_IO_IN | G_IO_HUP | G_IO_ERR);
		g_source_set_callback(wait.stdout_source,
			G_SOURCE_FUNC(on_command_stdout), &wait, NULL);
		g_source_attach(wait.stdout_source, context);
	}

	/*
	 * Attached to the context we pushed, not added with
	 * g_timeout_add_seconds().  That helper attaches to the DEFAULT main
	 * context, which this loop is not iterating -- so the timeout would
	 * never fire, and a locked password manager would hang startup exactly
	 * as it would have with no timeout at all.
	 */
	if (timeout_seconds > 0) {
		/* Use an exact monotonic deadline without seconds-source coalescing. */
		timeout_source = g_timeout_source_new(0);
		g_source_set_ready_time(timeout_source,
			g_get_monotonic_time() + (gint64)timeout_seconds * G_USEC_PER_SEC);
		g_source_set_callback(timeout_source, on_command_timeout, &wait, NULL);
		g_source_attach(timeout_source, context);
	}

	/*
	 * Done when the child has exited and stdout is closed: at end of file
	 * normally, or by the deadline when a descendant holds it open.  A
	 * killed child is waited for too, unless the reap grace runs out.
	 */
	while ((!wait.exited || wait.stdout_fd >= 0) && !wait.grace_expired)
		g_main_context_iteration(context, TRUE);

	/* Release every source while the context is still ours to iterate. */
	if (timeout_source != NULL)
		g_source_destroy(timeout_source);
	if (wait.grace_source != NULL) {
		g_source_destroy(wait.grace_source);
		g_clear_pointer(&wait.grace_source, g_source_unref);
	}
	command_close_stdout(&wait);
	g_source_destroy(wait.exit_source);
	g_clear_pointer(&wait.exit_source, g_source_unref);
	g_main_context_pop_thread_default(context);

	/*
	 * Every kill is behind us, so the zombie has done its job of holding
	 * the pid and pgid numbers: reap it now.  It has exited, so this does
	 * not block.  Then the pidfd goes, on every path -- including the one
	 * below that hands an unreaped command to the default context, whose
	 * child watch opens a pidfd of its own.
	 */
	if (wait.pidfd >= 0) {
		if (wait.exited && !wait.reaped) {
			siginfo_t info;
			gint rc;

			do {
				memset(&info, 0, sizeof(info));
				rc = waitid(P_PIDFD, (id_t)wait.pidfd, &info, WEXITED);
			} while (rc != 0 && errno == EINTR);
			wait.reaped = TRUE;
		}
		(void)close(wait.pidfd);
		wait.pidfd = -1;
	}

	/*
	 * Not exited within the grace, so never reaped: our pidfd and watch are
	 * gone, so give the pid to a child watch on the global default context
	 * rather than leave a zombie.  The locator names it; the output is
	 * never logged.
	 */
	if (!wait.exited) {
		g_child_watch_add(wait.pid, on_abandoned_command_exited, NULL);
		g_warning("secret command (pid %" G_PID_FORMAT ") was not reaped "
		          "%d seconds after SIGKILL; the main loop will reap it "
		          "when it exits: %s", wait.pid,
		          CLAWT_SECRET_COMMAND_REAP_GRACE_SECONDS, locator);
	}

	if (wait.too_large) {
		memset(output->str, 0, output->len);
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_SECRET,
		            "secret command printed more than %d KiB, which no "
		            "secret is: %s", CLAWT_SECRET_MAX_BYTES / 1024, locator);
		return NULL;
	}

	if (wait.timed_out) {
		*unanswered = TRUE;
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT,
		            "secret command did not finish within %u seconds: %s",
		            timeout_seconds, locator);
		return NULL;
	}

	if (wait.read_errno != 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_SECRET,
		            "secret command failed: reading its output: %s: %s",
		            g_strerror(wait.read_errno), locator);
		return NULL;
	}

	if (!g_spawn_check_wait_status(wait.wait_status, NULL)) {
		*unanswered = TRUE;
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_SECRET,
		            "secret command exited non-zero: %s", locator);
		return NULL;
	}

	if (output->len == 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_SECRET,
		            "secret command produced no output: %s", locator);
		return NULL;
	}

	/* An embedded NUL is invalid here too, so strlen() below is exact. */
	if (!g_utf8_validate_len(output->str, output->len, NULL)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_SECRET,
		            "secret command output is not valid UTF-8: %s", locator);
		return NULL;
	}

	length = output->len;
	while (length > 0 &&
	       (output->str[length - 1] == '\n' || output->str[length - 1] == '\r'))
		length--;

	if (length == 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_SECRET,
		            "secret command produced only whitespace: %s", locator);
		return NULL;
	}

	return g_strndup(output->str, length);
}

/*
 * @unanswered says whether a failure may be only for now: a command that
 * ran out of time, or left with an error, is what a locked password
 * manager does.  One whose entry was deleted leaves with an error too,
 * and the two cannot be told apart, so what is done with it is bounded in
 * time by whoever asks.  A file that is gone, a variable that is unset
 * and a command that answered with nothing have said no.
 */
static gchar *
resolve(ClawtSecretRef  *self,
        const gchar     *base_dir,
        guint            command_timeout_seconds,
        gboolean        *unanswered,
        GError         **error)
{
    *unanswered = FALSE;

    switch (self->backend) {
    case CLAWT_SECRET_BACKEND_FILE:
        return resolve_file(self->locator, base_dir, error);

    case CLAWT_SECRET_BACKEND_ENV:
        return resolve_env(self->locator, error);

    case CLAWT_SECRET_BACKEND_COMMAND:
        return resolve_command(self->locator, command_timeout_seconds,
                               unanswered, error);

    default:
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_SECRET,
                            "unknown secret backend");
        return NULL;
    }
}

gchar *
clawt_secret_ref_resolve(ClawtSecretRef  *self,
                         const gchar     *base_dir,
                         guint            command_timeout_seconds,
                         GError         **error)
{
    gboolean unanswered;

    g_return_val_if_fail(self != NULL, NULL);

    return resolve(self, base_dir, command_timeout_seconds, &unanswered,
                   error);
}

typedef struct {
    ClawtSecretRef *ref;
    gchar          *base_dir;
    guint           timeout;
    gboolean        unanswered;    /* written by the worker, read after it */
} ResolveJob;

static void
resolve_job_free(gpointer data)
{
    ResolveJob *job = data;

    clawt_secret_ref_free(job->ref);
    g_free(job->base_dir);
    g_free(job);
}

/* The secret is zeroed when nobody takes it. */
static void
secret_free(gpointer data)
{
    gchar *secret = data;

    if (secret != NULL)
        memset(secret, 0, strlen(secret));
    g_free(secret);
}

static void
resolve_thread(GTask *task, gpointer source, gpointer data,
               GCancellable *cancellable)
{
    ResolveJob *job = data;
    GError *error = NULL;
    gchar *secret;

    (void)source;
    (void)cancellable;

    secret = resolve(job->ref, job->base_dir, job->timeout, &job->unanswered,
                     &error);
    if (secret == NULL)
        g_task_return_error(task, error);
    else
        g_task_return_pointer(task, secret, secret_free);
}

void
clawt_secret_ref_resolve_async(ClawtSecretRef      *self,
                               const gchar         *base_dir,
                               guint                command_timeout_seconds,
                               GCancellable        *cancellable,
                               GAsyncReadyCallback  callback,
                               gpointer             user_data)
{
    g_autoptr(GTask) task = NULL;
    ResolveJob *job;

    g_return_if_fail(self != NULL);

    job = g_new0(ResolveJob, 1);
    job->ref = clawt_secret_ref_copy(self);
    job->base_dir = g_strdup(base_dir);
    job->timeout = command_timeout_seconds;

    task = g_task_new(NULL, cancellable, callback, user_data);
    g_task_set_source_tag(task, clawt_secret_ref_resolve_async);
    g_task_set_task_data(task, job, resolve_job_free);
    g_task_run_in_thread(task, resolve_thread);
}

gchar *
clawt_secret_ref_resolve_finish(GAsyncResult *result, GError **error)
{
    g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);

    return g_task_propagate_pointer(G_TASK(result), error);
}

gchar *
clawt_secret_ref_resolve_finish_full(GAsyncResult *result,
                                     gboolean *unanswered, GError **error)
{
    ResolveJob *job;

    g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
    g_return_val_if_fail(unanswered != NULL, NULL);

    job = g_task_get_task_data(G_TASK(result));
    *unanswered = job->unanswered;

    return g_task_propagate_pointer(G_TASK(result), error);
}

gchar *
clawt_secret_ref_describe(ClawtSecretRef *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    /*
     * The locator is included because it is not the secret and it is what
     * makes an error actionable -- "env:ANTHROPIC_API_KEY is not set" tells
     * you what to do; "a secret could not be resolved" does not.
     */
    return g_strdup_printf("%s:%s",
                           clawt_enum_to_nick(CLAWT_TYPE_SECRET_BACKEND,
                                              self->backend),
                           self->locator);
}
