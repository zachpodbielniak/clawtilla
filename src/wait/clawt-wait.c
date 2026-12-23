/*
 * clawt-wait.c - One condition an agent asked to be told about
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "wait/clawt-wait.h"
#include "chat/clawt-preamble.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <glib/gstdio.h>

/* Called after the workspace directory fd is open and before any
 * component is walked.  Tests swap a directory for a symlink in that
 * gap.  Production leaves it NULL. */
static void (*wait_open_seam)(void) = NULL;

/* The base gap for each kind, before any backoff. */
#define WAIT_CHEAP_SECONDS (15)
#define WAIT_COSTLY_SECONDS (60)

/* How much of a quoted command output a notice carries. */
#define WAIT_QUOTE_BYTES (1500)

static void
wait_clear(
	gpointer data
){
	ClawtWait *self = data;

	g_free(self->id);
	g_free(self->agent_id);
	g_free(self->room_id);
	g_free(self->channel);
	g_free(self->peer);
	g_free(self->label);
	g_free(self->note);
	g_free(self->job);
	g_free(self->owner_task);
	g_free(self->url);
	g_free(self->contains);
	g_free(self->path);
	g_free(self->task_id);
	g_free(self->command);
	g_free(self->condition);
	g_free(self->prior);
	g_free(self->last_result);
	g_free(self->quoted);
}

ClawtWait *
clawt_wait_new(
	ClawtWaitKind kind
){
	ClawtWait *self = g_atomic_rc_box_new0(ClawtWait);

	self->kind = kind;
	self->state = CLAWT_WAIT_PENDING;

	return self;
}

ClawtWait *
clawt_wait_ref(
	ClawtWait *self
){
	g_return_val_if_fail(self != NULL, NULL);

	return g_atomic_rc_box_acquire(self);
}

void
clawt_wait_unref(
	ClawtWait *self
){
	if (self != NULL)
		g_atomic_rc_box_release_full(self, wait_clear);
}

/* ── Names ───────────────────────────────────────────────────────── */

/*
 * Both tables are walked by the nick functions, never copied: the tool's
 * parameter text, the stored form and the IPC reply all spell a kind the
 * same way because they all ask here.
 */
static const gchar *const kind_nicks[] = {
	"url", "file", "task", "computer", "command", "condition"
};

static const gchar *const state_nicks[] = {
	"pending", "satisfied", "expired", "cancelled", "failed"
};

const gchar *
clawt_wait_kind_nick(
	ClawtWaitKind kind
){
	if ((guint)kind >= G_N_ELEMENTS(kind_nicks))
		return "unknown";

	return kind_nicks[kind];
}

gboolean
clawt_wait_kind_from_nick(
	const gchar   *nick,
	ClawtWaitKind *out_kind
){
	guint i;

	g_return_val_if_fail(out_kind != NULL, FALSE);

	if (nick == NULL)
		return FALSE;

	for (i = 0; i < G_N_ELEMENTS(kind_nicks); i++) {
		if (g_ascii_strcasecmp(nick, kind_nicks[i]) == 0) {
			*out_kind = (ClawtWaitKind)i;
			return TRUE;
		}
	}

	return FALSE;
}

const gchar *
clawt_wait_state_nick(
	ClawtWaitState state
){
	if ((guint)state >= G_N_ELEMENTS(state_nicks))
		return "unknown";

	return state_nicks[state];
}

static gboolean
state_from_nick(
	const gchar    *nick,
	ClawtWaitState *out_state
){
	guint i;

	for (i = 0; nick != NULL && i < G_N_ELEMENTS(state_nicks); i++) {
		if (g_strcmp0(nick, state_nicks[i]) == 0) {
			*out_state = (ClawtWaitState)i;
			return TRUE;
		}
	}

	return FALSE;
}

/* ── Decisions ───────────────────────────────────────────────────── */

gint64
clawt_wait_clamp_hours(
	gint64    asked,
	gboolean *out_clamped
){
	if (out_clamped != NULL)
		*out_clamped = FALSE;

	if (asked <= 0)
		return CLAWT_WAIT_DEFAULT_HOURS;

	if (asked > CLAWT_WAIT_MAX_HOURS) {
		if (out_clamped != NULL)
			*out_clamped = TRUE;

		return CLAWT_WAIT_MAX_HOURS;
	}

	return asked;
}

guint
clawt_wait_interval_seconds(
	ClawtWaitKind kind,
	guint         failures
){
	guint base = WAIT_COSTLY_SECONDS;
	guint gap;
	guint i;

	/*
	 * Every kind named, no default: a kind added later must say what a
	 * look at it costs rather than inheriting the cheap answer.
	 */
	switch (kind) {
	case CLAWT_WAIT_FILE:
	case CLAWT_WAIT_TASK:
		base = WAIT_CHEAP_SECONDS;
		break;

	case CLAWT_WAIT_URL:
		base = CLAWT_WAIT_URL_MIN_SECONDS;
		break;

	case CLAWT_WAIT_COMPUTER:
	case CLAWT_WAIT_COMMAND:
	case CLAWT_WAIT_CONDITION:
		base = WAIT_COSTLY_SECONDS;
		break;
	}

	gap = base;

	/* Doubling by loop rather than shift, so a large count cannot overflow. */
	for (i = 0; i < failures && gap < CLAWT_WAIT_MAX_BACKOFF_SECONDS; i++)
		gap *= 2;

	if (gap > CLAWT_WAIT_MAX_BACKOFF_SECONDS)
		gap = CLAWT_WAIT_MAX_BACKOFF_SECONDS;

	if (kind == CLAWT_WAIT_URL && gap < CLAWT_WAIT_URL_MIN_SECONDS)
		gap = CLAWT_WAIT_URL_MIN_SECONDS;

	return gap;
}

/*
 * Case-insensitive containment, by casefolding both sides.
 *
 * A page that says "Shipped" satisfies a wait for "shipped": the agent
 * wrote the text from memory of what the page says, and a wait that
 * failed on capitalisation would run for a week and expire.
 */
static gboolean
contains_folded(
	const gchar *haystack,
	const gchar *needle
){
	g_autofree gchar *valid = NULL;
	g_autofree gchar *folded_haystack = NULL;
	g_autofree gchar *folded_needle = NULL;

	if (needle == NULL || *needle == '\0')
		return TRUE;

	if (haystack == NULL)
		return FALSE;

	/* A page is not promised to be UTF-8; casefolding requires it. */
	valid = g_utf8_make_valid(haystack, -1);
	folded_haystack = g_utf8_casefold(valid, -1);
	folded_needle = g_utf8_casefold(needle, -1);

	return strstr(folded_haystack, folded_needle) != NULL;
}

ClawtWaitVerdict
clawt_wait_decide_url(
	ClawtWait   *self,
	guint        status,
	const gchar *body
){
	gboolean status_ok;

	g_return_val_if_fail(self != NULL, CLAWT_WAIT_UNANSWERED);

	if (status == 0)
		return CLAWT_WAIT_UNANSWERED;

	if (self->status > 0)
		status_ok = (status == (guint)self->status);
	else
		status_ok = (status >= 200 && status < 300);

	/*
	 * Overloaded or broken, unless that is the very answer wanted.  A
	 * wait for "the 503 page goes away" asks for a 200 and is backed
	 * off while it gets 503s, which is the polite thing; a wait for
	 * "it starts returning 503" asks for 503 and gets it.
	 */
	if (!status_ok && (status == 429 || status >= 500))
		return CLAWT_WAIT_UNANSWERED;

	if (!status_ok)
		return CLAWT_WAIT_NOT_YET;

	return contains_folded(body, self->contains)
		? CLAWT_WAIT_MET : CLAWT_WAIT_NOT_YET;
}

ClawtWaitVerdict
clawt_wait_decide_file(
	ClawtWait *self,
	gboolean   exists,
	gint64     size,
	gint64     mtime
){
	g_return_val_if_fail(self != NULL, CLAWT_WAIT_UNANSWERED);

	if (!self->on_change)
		return exists ? CLAWT_WAIT_MET : CLAWT_WAIT_NOT_YET;

	if (!exists)
		return CLAWT_WAIT_NOT_YET;

	if (!self->baseline_exists)
		return CLAWT_WAIT_MET;

	return (size != self->baseline_size || mtime != self->baseline_mtime)
		? CLAWT_WAIT_MET : CLAWT_WAIT_NOT_YET;
}

ClawtWaitVerdict
clawt_wait_decide_task(
	ClawtWait *self,
	gboolean   known,
	gboolean   finished
){
	g_return_val_if_fail(self != NULL, CLAWT_WAIT_UNANSWERED);

	if (!known)
		return CLAWT_WAIT_IMPOSSIBLE;

	return finished ? CLAWT_WAIT_MET : CLAWT_WAIT_NOT_YET;
}

ClawtWaitVerdict
clawt_wait_decide_exec(
	ClawtWait *self,
	gboolean   ran,
	gint       exit_status
){
	g_return_val_if_fail(self != NULL, CLAWT_WAIT_UNANSWERED);

	if (self->kind == CLAWT_WAIT_COMPUTER)
		return (ran && exit_status == 0) ? CLAWT_WAIT_MET : CLAWT_WAIT_NOT_YET;

	if (!ran)
		return CLAWT_WAIT_UNANSWERED;

	return (exit_status == self->exit_status)
		? CLAWT_WAIT_MET : CLAWT_WAIT_NOT_YET;
}

/* ── Files ───────────────────────────────────────────────────────── */

gchar *
clawt_wait_path_refusal(
	const gchar *path
){
	g_auto(GStrv) parts = NULL;
	guint i;

	if (path == NULL || *path == '\0')
		return g_strdup("A path is needed, relative to your workspace.");

	if (g_path_is_absolute(path) || path[0] == '~')
		return g_strdup_printf(
			"%s is not inside your workspace. Give the path relative to "
			"it -- build/out.log, not /home/.../build/out.log.", path);

	parts = g_strsplit(path, "/", -1);

	for (i = 0; parts[i] != NULL; i++) {
		if (g_strcmp0(parts[i], "..") == 0)
			return g_strdup_printf(
				"%s climbs out of your workspace with '..'. Only files "
				"inside it can be watched.", path);
	}

	return NULL;
}

void
clawt_wait_set_open_seam(
	void (*seam)(void)
){
	wait_open_seam = seam;
}

static gboolean
component_skipped(
	const gchar *part
){
	return part[0] == '\0' || g_strcmp0(part, ".") == 0;
}

static gboolean
component_is_last(
	gchar **parts,
	guint   index
){
	guint j;

	for (j = index + 1; parts[j] != NULL; j++) {
		if (!component_skipped(parts[j]))
			return FALSE;
	}

	return TRUE;
}

int
clawt_wait_open_in_workspace(
	const gchar  *workspace,
	const gchar  *path,
	gboolean      want_directory,
	gboolean     *out_missing,
	GError      **error
){
	g_autofree gchar *refusal = NULL;
	g_auto(GStrv) parts = NULL;
	int fd = -1;
	guint i;

	if (out_missing != NULL)
		*out_missing = FALSE;

	refusal = clawt_wait_path_refusal(path);

	if (refusal != NULL) {
		g_set_error_literal(error, CLAWT_ERROR,
		                    CLAWT_ERROR_PERMISSION_DENIED, refusal);
		return -1;
	}

	if (workspace == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		                    "there is no workspace to look in");
		return -1;
	}

	/*
	 * The workspace directory itself may be a symlink and is followed
	 * once, here.  Every component under it is opened with O_NOFOLLOW.
	 */
	fd = open(workspace, O_RDONLY | O_DIRECTORY | O_CLOEXEC);

	if (fd < 0) {
		gint saved = errno;

		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "the workspace %s cannot be read: %s", workspace,
		            g_strerror(saved));
		return -1;
	}

	if (wait_open_seam != NULL)
		wait_open_seam();

	parts = g_strsplit(path, "/", -1);

	for (i = 0; parts[i] != NULL; i++) {
		int next;
		int flags;
		gboolean last;

		if (component_skipped(parts[i]))
			continue;

		last = component_is_last(parts, i);

		/*
		 * O_NONBLOCK because open() of a FIFO for reading waits for
		 * a writer, on the daemon's main loop: a `mkfifo out.log`
		 * in the workspace hung the whole daemon on the first probe
		 * (VENTURE #743).  It changes nothing for a directory or a
		 * regular file, and what the last component turns out to
		 * be is checked below, before anybody reads from it.
		 */
		flags = O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;

		if (!last || want_directory)
			flags |= O_DIRECTORY;

		do {
			next = openat(fd, parts[i], flags);
		} while (next < 0 && errno == EINTR);

		if (next < 0) {
			gint saved = errno;
			gboolean is_link = FALSE;

			/*
			 * O_NOFOLLOW on a symlink is ELOOP.  O_DIRECTORY as
			 * well can be ENOTDIR, because the link itself is not
			 * a directory and was not followed.  fstatat tells
			 * those apart from a real non-directory.
			 */
			if (saved == ELOOP || saved == EMLINK || saved == ENOTDIR) {
				GStatBuf linked;

				if (fstatat(fd, parts[i], &linked,
				            AT_SYMLINK_NOFOLLOW) == 0 &&
				    S_ISLNK(linked.st_mode))
					is_link = TRUE;
			}

			close(fd);

			if (is_link) {
				g_set_error(error, CLAWT_ERROR,
				            CLAWT_ERROR_PERMISSION_DENIED,
				            "%s is a symbolic link, and a condition does "
				            "not follow links", path);
				return -1;
			}

			if (saved == ENOENT || saved == ENOTDIR) {
				if (out_missing != NULL)
					*out_missing = TRUE;

				return -1;
			}

			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			            "%s cannot be examined: %s", path,
			            g_strerror(saved));
			return -1;
		}

		close(fd);
		fd = next;

		/*
		 * Only a regular file or a directory is something a
		 * condition can look at.  A FIFO, a socket or a device
		 * would block a read, or mean nothing to stat, so it is
		 * refused here, at the one open every stat and read goes
		 * through, rather than after a caller has started reading.
		 */
		if (last && !want_directory) {
			GStatBuf info;

			if (fstat(fd, &info) != 0) {
				gint saved = errno;

				close(fd);
				g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
				            "%s cannot be examined: %s", path,
				            g_strerror(saved));
				return -1;
			}

			if (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode)) {
				close(fd);
				g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
				            "%s is not a regular file or a directory, "
				            "and a condition does not open a pipe, a "
				            "socket or a device", path);
				return -1;
			}
		}
	}

	return fd;
}

gboolean
clawt_wait_stat_in_workspace(
	const gchar  *workspace,
	const gchar  *path,
	gboolean     *out_exists,
	gint64       *out_size,
	gint64       *out_mtime,
	GError      **error
){
	gboolean missing = FALSE;
	int fd;
	GStatBuf info;

	g_return_val_if_fail(out_exists != NULL, FALSE);
	g_return_val_if_fail(out_size != NULL, FALSE);
	g_return_val_if_fail(out_mtime != NULL, FALSE);

	*out_exists = FALSE;
	*out_size = 0;
	*out_mtime = 0;

	fd = clawt_wait_open_in_workspace(workspace, path, FALSE, &missing,
	                                  error);

	if (fd < 0)
		return missing;

	if (fstat(fd, &info) != 0) {
		gint saved = errno;

		close(fd);

		if (saved == ENOENT)
			return TRUE;

		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "%s cannot be examined: %s", path, g_strerror(saved));
		return FALSE;
	}

	close(fd);
	*out_exists = TRUE;
	*out_size = (gint64)info.st_size;
	*out_mtime = (gint64)info.st_mtim.tv_sec * G_USEC_PER_SEC +
	             (gint64)(info.st_mtim.tv_nsec / 1000);

	return TRUE;
}

/*
 * CRLF and a bare CR become LF, in place of a second copy when the
 * file has no CR.  The source length does not include a trailing NUL
 * the caller already planted.
 */
static gchar *
normalize_newlines(
	gchar *text,
	gsize  length
){
	gchar *out;
	gsize i;
	gsize j = 0;
	gboolean cr = FALSE;

	for (i = 0; i < length; i++) {
		if (text[i] == '\r')
			cr = TRUE;
	}

	if (!cr)
		return text;

	out = g_malloc(length + 1);

	for (i = 0; i < length; i++) {
		if (text[i] == '\r') {
			out[j++] = '\n';

			if (i + 1 < length && text[i + 1] == '\n')
				i++;
		} else {
			out[j++] = text[i];
		}
	}

	out[j] = '\0';
	g_free(text);

	return out;
}

gboolean
clawt_wait_read_in_workspace(
	const gchar  *workspace,
	const gchar  *path,
	gchar       **out_text,
	GError      **error
){
	gboolean missing = FALSE;
	int fd;
	GStatBuf info;
	gchar *buf;
	gsize size;
	gsize got = 0;

	g_return_val_if_fail(out_text != NULL, FALSE);

	*out_text = NULL;

	fd = clawt_wait_open_in_workspace(workspace, path, FALSE, &missing,
	                                  error);

	if (fd < 0)
		return missing;

	if (fstat(fd, &info) != 0) {
		gint saved = errno;

		close(fd);
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "%s cannot be examined: %s", path, g_strerror(saved));
		return FALSE;
	}

	if (!S_ISREG(info.st_mode)) {
		close(fd);
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "%s is not a regular file", path);
		return FALSE;
	}

	if (info.st_size < 0 ||
	    (guint64)info.st_size > (guint64)CLAWT_FILE_CONTENT_MAX) {
		close(fd);
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "%s is larger than 1 MiB", path);
		return FALSE;
	}

	size = (gsize)info.st_size;
	buf = g_malloc(size + 1);

	while (got < size) {
		gssize nread = read(fd, buf + got, size - got);

		if (nread < 0) {
			gint saved = errno;

			if (saved == EINTR)
				continue;

			close(fd);
			g_free(buf);
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			            "%s cannot be read: %s", path, g_strerror(saved));
			return FALSE;
		}

		if (nread == 0)
			break;

		got += (gsize)nread;
	}

	close(fd);
	buf[got] = '\0';

	/*
	 * A NUL is not text even when the bytes around it are valid
	 * UTF-8: the fact is a C string, and a cut at the NUL would
	 * judge a prefix.
	 */
	if (memchr(buf, '\0', got) != NULL ||
	    !g_utf8_validate(buf, (gssize)got, NULL)) {
		g_free(buf);
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "%s is not UTF-8", path);
		return FALSE;
	}

	*out_text = normalize_newlines(buf, got);

	return TRUE;
}

/* ── Words ───────────────────────────────────────────────────────── */

const gchar *
clawt_wait_display_label(
	ClawtWait *self
){
	g_return_val_if_fail(self != NULL, NULL);

	if (self->job != NULL && *self->job != '\0')
		return self->job;

	return self->label;
}

void
clawt_wait_summarize(
	GPtrArray        *waits,
	ClawtWaitSummary *out
){
	ClawtWait *newest = NULL;
	guint i;

	g_return_if_fail(out != NULL);

	memset(out, 0, sizeof(*out));

	for (i = 0; waits != NULL && i < waits->len; i++) {
		ClawtWait *wait = g_ptr_array_index(waits, i);

		/*
		 * Only what is still being looked at.  The manager holds
		 * nothing else, but an array built from another source -- a
		 * test, a reply being redrawn -- might, and an ended wait is
		 * not a reason the agent is waiting.
		 */
		if (wait == NULL || wait->state != CLAWT_WAIT_PENDING)
			continue;

		out->pending++;

		if (out->since == 0 || wait->created_at < out->since)
			out->since = wait->created_at;

		if (newest == NULL || wait->created_at > newest->created_at ||
		    (wait->created_at == newest->created_at &&
		     g_strcmp0(wait->id, newest->id) > 0))
			newest = wait;
	}

	if (newest != NULL) {
		out->label = clawt_wait_display_label(newest);
		out->newest_at = newest->created_at;
	}
}

gchar *
clawt_wait_describe(
	ClawtWait *self
){
	GString *out;

	g_return_val_if_fail(self != NULL, NULL);

	out = g_string_new(NULL);

	switch (self->kind) {
	case CLAWT_WAIT_URL:
		g_string_append(out, self->url != NULL ? self->url : "(no URL)");

		if (self->status > 0)
			g_string_append_printf(out, " answers %d", self->status);
		else
			g_string_append(out, " answers 2xx");

		if (self->contains != NULL && *self->contains != '\0')
			g_string_append_printf(out, " and contains \"%s\"",
			                       self->contains);
		break;

	case CLAWT_WAIT_FILE:
		g_string_append_printf(out, "%s %s",
		                       self->path != NULL ? self->path : "(no path)",
		                       self->on_change ? "changes" : "exists");
		break;

	case CLAWT_WAIT_TASK:
		g_string_append_printf(out, "task %s settles",
		                       self->task_id != NULL ? self->task_id : "?");
		break;

	case CLAWT_WAIT_COMPUTER:
		g_string_append(out, "the computer answers");
		break;

	case CLAWT_WAIT_COMMAND:
		g_string_append_printf(out, "`%s` exits %d",
		                       self->command != NULL ? self->command : "?",
		                       self->exit_status);
		break;

	case CLAWT_WAIT_CONDITION:
		g_string_append(out, "a condition holds");
		break;
	}

	return g_string_free(out, FALSE);
}

/*
 * How long something ran, for a notice: "3h", "2d 4h", "12m".
 */
static gchar *
duration_words(
	gint64 microseconds
){
	gint64 minutes = microseconds / G_USEC_PER_SEC / 60;

	if (minutes < 1)
		return g_strdup("under a minute");

	if (minutes < 60)
		return g_strdup_printf("%" G_GINT64_FORMAT "m", minutes);

	if (minutes < 24 * 60)
		return g_strdup_printf("%" G_GINT64_FORMAT "h %" G_GINT64_FORMAT "m",
		                       minutes / 60, minutes % 60);

	return g_strdup_printf("%" G_GINT64_FORMAT "d %" G_GINT64_FORMAT "h",
	                       minutes / (24 * 60), (minutes / 60) % 24);
}

static gchar *
compose_notice(
	ClawtWait   *self,
	const gchar *channel_label,
	const gchar *task_id,
	gint64       now
){
	g_autoptr(GString) body = NULL;
	g_autofree gchar *label = NULL;
	g_autofree gchar *condition = NULL;
	g_autofree gchar *escaped_condition = NULL;
	g_autofree gchar *seen = NULL;
	g_autofree gchar *note = NULL;
	g_autofree gchar *quoted = NULL;
	g_autofree gchar *waited = NULL;

	g_return_val_if_fail(self != NULL, NULL);

	/*
	 * Everything quoted is escaped, because none of it is the daemon's:
	 * the label and the note are what the agent wrote, the condition
	 * repeats a URL and a command it chose, and what the probe saw is a
	 * page or a program's output.  The daemon's own sentences around
	 * them keep their marker.
	 */
	label = clawt_preamble_escape(self->label != NULL ? self->label : "");
	condition = clawt_wait_describe(self);
	escaped_condition = clawt_preamble_escape(condition);
	seen = clawt_preamble_escape(self->last_result);
	note = clawt_preamble_escape(self->note);

	if (self->quoted != NULL && *self->quoted != '\0') {
		g_autofree gchar *clipped =
			clawt_utf8_truncate(self->quoted, WAIT_QUOTE_BYTES, TRUE);

		quoted = clawt_preamble_escape(clipped);
	}

	waited = duration_words(now - self->created_at);
	body = g_string_new(NULL);

	/*
	 * Every end named, no default: -Wswitch is what catches a state
	 * added later and reported as nothing.
	 */
	switch (self->state) {
	case CLAWT_WAIT_PENDING:
		g_string_append_printf(body,
			"[clawtilla] Your wait %s is still pending.", self->id);
		return g_string_free(g_steal_pointer(&body), FALSE);

	case CLAWT_WAIT_SATISFIED:
		g_string_append_printf(body,
			"[clawtilla] The wait you set is over: %s\n\n"
			"Condition met after %s: %s\n",
			label, waited, escaped_condition);
		break;

	case CLAWT_WAIT_EXPIRED:
		g_string_append_printf(body,
			"[clawtilla] Your wait expired before its condition held: "
			"%s\n\nclawtilla stopped checking after %s. The condition was: "
			"%s\n",
			label, waited, escaped_condition);
		break;

	case CLAWT_WAIT_CANCELLED:
		g_string_append_printf(body,
			"[clawtilla] %s cancelled your wait: %s\n\n"
			"Nothing is checking %s any more.\n",
			/* told while the request that cancelled it is answered */
			g_strcmp0(clawt_change_actor_get_via(), "cli") == 0
				? clawt_change_actor_get() : "Your operator",
			label, escaped_condition);
		break;

	case CLAWT_WAIT_FAILED:
		g_string_append_printf(body,
			"[clawtilla] Your wait ended without its condition holding: "
			"%s\n\nThe condition was %s, and it can no longer be checked.\n",
			label, escaped_condition);
		break;
	}

	if (seen != NULL && *seen != '\0')
		g_string_append_printf(body, "Last check saw: %s\n", seen);

	if (quoted != NULL)
		g_string_append_printf(body, "Output:\n%s\n", quoted);

	if (note != NULL && *note != '\0')
		g_string_append_printf(body,
			"\nWhen you set it, you asked to be reminded:\n%s\n", note);

	/*
	 * Where the closing text goes is the one thing that differs.  In a
	 * clawtilla room nobody reads it; in a conversation on the agent's
	 * own channel it is posted to the person the agent was talking to,
	 * who is very likely the one waiting to hear.  And in the room of a
	 * task the agent is working on, the turn is a turn of that task
	 * (VENTURE #193): what it ends with is the task's result, exactly
	 * as the assignment said, unless clawtilla_task_progress keeps it
	 * open.  Telling it the text goes nowhere there was how a finished
	 * gate's hand-back was written and lost.
	 */
	if (task_id != NULL)
		g_string_append_printf(body,
			"\n[clawtilla] This was wait %s, set while you were working on "
			"task %s, and this turn is a turn of that task. When the work "
			"is done, call clawtilla_task_complete with the result; if you "
			"just finish your turn, your final message becomes the result, "
			"unconfirmed, for the delegator to review. If you are stopping "
			"with work still open (another wait, a gate still running), call "
			"clawtilla_task_progress before you end the turn, or what you "
			"write is taken as the result.", self->id, task_id);
	else if (channel_label != NULL)
		g_string_append_printf(body,
			"\n[clawtilla] This was wait %s. You are back in the %s "
			"conversation you set it from: what you write at the end of "
			"this turn is posted in this room, to whoever you were "
			"answering, so say there what came of it.", self->id,
			channel_label);
	else
		g_string_append_printf(body,
			"\n[clawtilla] This was wait %s. If your operator asked to be "
			"told, tell them now with clawtilla_message_user. This notice "
			"closes the exchange -- nothing you write at the end of this "
			"turn is sent anywhere.", self->id);

	return g_string_free(g_steal_pointer(&body), FALSE);
}

gchar *
clawt_wait_compose_notice(
	ClawtWait *self,
	gint64     now
){
	g_return_val_if_fail(self != NULL, NULL);

	return compose_notice(self, NULL, NULL, now);
}

gchar *
clawt_wait_compose_task_notice(
	ClawtWait   *self,
	const gchar *task_id,
	gint64       now
){
	g_return_val_if_fail(self != NULL, NULL);
	g_return_val_if_fail(task_id != NULL, NULL);

	return compose_notice(self, NULL, task_id, now);
}

gchar *
clawt_wait_compose_channel_notice(
	ClawtWait   *self,
	const gchar *channel_label,
	gint64       now
){
	g_return_val_if_fail(self != NULL, NULL);
	g_return_val_if_fail(channel_label != NULL, NULL);

	return compose_notice(self, channel_label, NULL, now);
}

/* ── The stored form ─────────────────────────────────────────────── */

static void
add_string(
	JsonBuilder *builder,
	const gchar *name,
	const gchar *value
){
	if (value == NULL)
		return;

	json_builder_set_member_name(builder, name);
	json_builder_add_string_value(builder, value);
}

static void
add_int(
	JsonBuilder *builder,
	const gchar *name,
	gint64       value
){
	json_builder_set_member_name(builder, name);
	json_builder_add_int_value(builder, value);
}

JsonNode *
clawt_wait_to_json(
	ClawtWait *self
){
	g_autoptr(JsonBuilder) builder = NULL;

	g_return_val_if_fail(self != NULL, NULL);

	builder = json_builder_new();
	json_builder_begin_object(builder);

	add_string(builder, "id", self->id);
	add_string(builder, "agent", self->agent_id);
	add_string(builder, "room", self->room_id);
	add_string(builder, "channel", self->channel);
	add_string(builder, "peer", self->peer);
	add_string(builder, "label", self->label);
	add_string(builder, "note", self->note);
	add_string(builder, "job", self->job);
	add_string(builder, "owner_task", self->owner_task);
	add_string(builder, "kind", clawt_wait_kind_nick(self->kind));
	add_string(builder, "state", clawt_wait_state_nick(self->state));

	add_string(builder, "url", self->url);
	add_int(builder, "status", self->status);
	add_string(builder, "contains", self->contains);

	add_string(builder, "path", self->path);
	json_builder_set_member_name(builder, "on_change");
	json_builder_add_boolean_value(builder, self->on_change);
	json_builder_set_member_name(builder, "baseline_exists");
	json_builder_add_boolean_value(builder, self->baseline_exists);
	add_int(builder, "baseline_size", self->baseline_size);
	add_int(builder, "baseline_mtime", self->baseline_mtime);

	add_string(builder, "task", self->task_id);

	add_string(builder, "command", self->command);
	add_int(builder, "exit_status", self->exit_status);
	add_string(builder, "condition", self->condition);
	add_string(builder, "prior", self->prior);

	add_int(builder, "created_at", self->created_at);
	add_int(builder, "expires_at", self->expires_at);
	add_int(builder, "last_check_at", self->last_check_at);
	add_int(builder, "next_check_at", self->next_check_at);
	add_int(builder, "ended_at", self->ended_at);
	add_int(builder, "checks", (gint64)self->checks);
	add_int(builder, "failures", (gint64)self->failures);
	add_string(builder, "last_result", self->last_result);
	add_string(builder, "quoted", self->quoted);

	json_builder_end_object(builder);

	return json_builder_get_root(builder);
}

static gchar *
dup_member(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = json_object_get_member(object, name);

	if (node == NULL || JSON_NODE_TYPE(node) != JSON_NODE_VALUE ||
	    json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;

	return g_strdup(json_node_get_string(node));
}

static gint64
int_member(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = json_object_get_member(object, name);

	if (node == NULL || JSON_NODE_TYPE(node) != JSON_NODE_VALUE ||
	    json_node_get_value_type(node) != G_TYPE_INT64)
		return 0;

	return json_node_get_int(node);
}

static gboolean
boolean_member(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = json_object_get_member(object, name);

	if (node == NULL || JSON_NODE_TYPE(node) != JSON_NODE_VALUE ||
	    json_node_get_value_type(node) != G_TYPE_BOOLEAN)
		return FALSE;

	return json_node_get_boolean(node);
}

ClawtWait *
clawt_wait_from_json(
	JsonNode  *node,
	GError   **error
){
	g_autoptr(ClawtWait) wait = NULL;
	g_autofree gchar *kind_nick = NULL;
	g_autofree gchar *state_nick = NULL;
	ClawtWaitKind kind;
	ClawtWaitState state = CLAWT_WAIT_PENDING;
	JsonObject *object;

	/* A type check is not a pointer check: see AGENTS.md, "The wire". */
	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node) ||
	    json_node_get_object(node) == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "a wait record is not a JSON object");
		return NULL;
	}

	object = json_node_get_object(node);
	kind_nick = dup_member(object, "kind");

	/*
	 * A nick the five original kinds and "condition" know wins.  A
	 * leaf name, or a record that carries a `when` object, is the
	 * condition kind.  Anything else is still an unknown kind.
	 */
	if (!clawt_wait_kind_from_nick(kind_nick, &kind)) {
		JsonNode *when = json_object_get_member(object, "when");
		gboolean leaf = kind_nick != NULL &&
		                clawt_condition_leaf_lookup(kind_nick) != NULL;

		if (leaf || (when != NULL && JSON_NODE_HOLDS_OBJECT(when)))
			kind = CLAWT_WAIT_CONDITION;
		else {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			            "a wait record has an unknown kind '%s'",
			            kind_nick != NULL ? kind_nick : "(none)");
			return NULL;
		}
	}

	state_nick = dup_member(object, "state");

	if (state_nick != NULL && !state_from_nick(state_nick, &state)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "a wait record has an unknown state '%s'", state_nick);
		return NULL;
	}

	wait = clawt_wait_new(kind);
	wait->state = state;
	wait->id = dup_member(object, "id");
	wait->agent_id = dup_member(object, "agent");
	wait->room_id = dup_member(object, "room");
	/* absent in every record written before 0.82.0: a clawtilla room */
	wait->channel = dup_member(object, "channel");
	wait->peer = dup_member(object, "peer");
	wait->label = dup_member(object, "label");
	wait->note = dup_member(object, "note");
	/* absent in every record written before 0.78.0, which is no job */
	wait->job = dup_member(object, "job");
	wait->owner_task = dup_member(object, "owner_task");

	wait->url = dup_member(object, "url");
	wait->status = (gint)int_member(object, "status");
	wait->contains = dup_member(object, "contains");

	wait->path = dup_member(object, "path");
	wait->on_change = boolean_member(object, "on_change");
	wait->baseline_exists = boolean_member(object, "baseline_exists");
	wait->baseline_size = int_member(object, "baseline_size");
	wait->baseline_mtime = int_member(object, "baseline_mtime");

	wait->task_id = dup_member(object, "task");

	wait->command = dup_member(object, "command");
	wait->exit_status = (gint)int_member(object, "exit_status");
	wait->condition = dup_member(object, "condition");

	if (wait->kind == CLAWT_WAIT_CONDITION && wait->condition == NULL) {
		JsonNode *when = json_object_get_member(object, "when");
		g_autoptr(JsonGenerator) generator = json_generator_new();
		JsonNode *held = NULL;

		if (when != NULL && JSON_NODE_HOLDS_OBJECT(when))
			held = when;
		else
			held = node;

		json_generator_set_root(generator, held);
		wait->condition = json_generator_to_data(generator, NULL);
	}

	/* absent before 0.96.0, which is a first look */
	wait->prior = dup_member(object, "prior");

	wait->created_at = int_member(object, "created_at");
	wait->expires_at = int_member(object, "expires_at");
	wait->last_check_at = int_member(object, "last_check_at");
	wait->next_check_at = int_member(object, "next_check_at");
	wait->ended_at = int_member(object, "ended_at");
	wait->checks = (guint)int_member(object, "checks");
	wait->failures = (guint)int_member(object, "failures");
	wait->last_result = dup_member(object, "last_result");
	wait->quoted = dup_member(object, "quoted");

	if (wait->id == NULL || wait->agent_id == NULL || wait->room_id == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "a wait record has no id, agent or room");
		return NULL;
	}

	return g_steal_pointer(&wait);
}
