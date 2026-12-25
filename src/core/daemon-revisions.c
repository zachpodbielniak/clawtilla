/*
 * daemon-revisions.c - Version history: what is kept, and putting it back
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * - Where versions come from: every clawt_config_save() (an observer
 *   the config library calls), a reload that found the file edited by
 *   hand, agent.file_write on a persona file, and every skill the
 *   library writes (::skill-written) -- the daemon's tools, a taught
 *   skill and an accepted proposal alike.  On start the current text of
 *   each is recorded too, so the first change has something to compare
 *   with; an unchanged text is never kept twice.
 * - revision.list / revision.show / revision.diff / revision.restore.
 *   A restore is a save: it goes back through the same path a person's
 *   edit would, and becomes the newest revision itself.
 */

#include "clawtilla.h"
#include "core/clawt-daemon-private.h"

/* How many versions of one subject are kept. */
#define REVISIONS_KEEP_PER_SUBJECT (200)

static ClawtDaemon *observed = NULL;

/* clawt_config_save()'s observer: one daemon per process. */
static void
on_config_saved(
	ClawtConfig *config,
	const gchar *text,
	gpointer     user_data
){
	ClawtDaemon *self = user_data;

	if (self != observed)
		return;

	/* Notes first: they do not depend on the history having opened. */
	clawt_daemon_change_notes_saved(self, text);

	if (self->revisions == NULL)
		return;

	/*
	 * The actor whoever started this save pushed, so the history and the
	 * note name the same author; revision_author still wins for the two
	 * writers that set it on purpose (a restore, an import).  Kept on the
	 * store's own thread (VENTURE #247): the names are copied now.
	 */
	clawt_revisions_record_later(self->revisions, "config", "config", text,
	                             NULL,
	                             self->revision_author != NULL
	                                 ? self->revision_author
	                                 : clawt_change_actor_get(),
	                             self->revision_note != NULL
	                                 ? self->revision_note
	                                 : clawt_config_get_saving_note(config));
}

void
clawt_daemon_revisions_record_file(
	ClawtDaemon *self,
	const gchar *kind,
	const gchar *subject,
	const gchar *path,
	const gchar *author
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->revisions == NULL || path == NULL)
		return;

	/* Read and kept on the store's own thread (VENTURE #247). */
	clawt_revisions_record_later(self->revisions, kind, subject, NULL, path,
	                             author, self->revision_note);
}

void
clawt_daemon_revisions_record_text(
	ClawtDaemon *self,
	const gchar *kind,
	const gchar *subject,
	const gchar *text,
	const gchar *author
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->revisions == NULL || text == NULL)
		return;

	clawt_revisions_record_later(self->revisions, kind, subject, text, NULL,
	                             author, self->revision_note);
}

/* ::skill-written: the SKILL.md the library just wrote. */
static void
on_skill_written(
	ClawtSkillLibrary *library,
	const gchar       *name,
	const gchar       *text,
	gpointer           user_data
){
	ClawtDaemon *self = user_data;

	(void)library;

	if (self->revisions == NULL)
		return;

	clawt_revisions_record_later(self->revisions, "skill", name, text, NULL,
	                             self->revision_author, self->revision_note);
}

void
clawt_daemon_revisions_watch_skills(
	ClawtDaemon *self
){
	g_autoptr(GPtrArray) skills = NULL;
	guint i;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->revisions == NULL || self->skills == NULL ||
	    g_object_get_data(G_OBJECT(self->skills), "clawt-revisions") != NULL)
		return;

	g_object_set_data(G_OBJECT(self->skills), "clawt-revisions",
	                  GINT_TO_POINTER(1));
	g_signal_connect(self->skills, "skill-written",
	                 G_CALLBACK(on_skill_written), self);

	/* The baseline: each skill of the library's own, as it is now. */
	skills = clawt_skill_library_list(self->skills);

	for (i = 0; skills != NULL && i < skills->len; i++) {
		ClawtSkill *skill = g_ptr_array_index(skills, i);
		g_autofree gchar *path = NULL;

		if (clawt_skill_get_directory(skill) == NULL)
			continue;

		path = g_build_filename(clawt_skill_get_directory(skill), "SKILL.md",
		                        NULL);
		clawt_daemon_revisions_record_file(self, "skill",
		                                   clawt_skill_get_name(skill), path,
		                                   "clawtilla");
	}
}

void
clawt_daemon_revisions_setup(
	ClawtDaemon            *self,
	ClawtDaemonStartStores *opened
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));
	g_return_if_fail(opened != NULL);

	/*
	 * The observer first, and whether or not the history opens: the
	 * change notes ride the same observer and must not depend on a
	 * database they never read.
	 */
	clawt_daemon_change_notes_rebase(self);
	observed = self;
	clawt_config_set_save_observer(on_config_saved, self);

	/* Opened beside tasks.db, off the main thread (VENTURE #726). */
	self->revisions = g_steal_pointer(&opened->revisions);

	if (self->revisions == NULL) {
		g_warning("revisions: %s: %s; no history is kept until it opens",
		          opened->revisions_path,
		          opened->revisions_error != NULL
		              ? opened->revisions_error->message
		              : "unknown error");
		return;
	}

	/*
	 * The config's baseline here; each agent's persona files are recorded
	 * as its workspace is rendered (after scaffolding, which may not have
	 * happened yet), by clawt_daemon_revisions_record_persona().
	 */
	clawt_daemon_revisions_record_file(self, "config", "config",
	                                   self->config_path, "clawtilla");

	clawt_daemon_revisions_watch_skills(self);
	clawt_revisions_prune_later(self->revisions, REVISIONS_KEEP_PER_SUBJECT);
}

void
clawt_daemon_revisions_record_persona(
	ClawtDaemon      *self,
	ClawtAgentConfig *agent,
	const gchar      *only,
	const gchar      *author
){
	const ClawtWorkspaceFile *files;
	g_autofree gchar *workspace = NULL;
	gboolean follow;
	guint n = 0;
	guint i;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->revisions == NULL || agent == NULL)
		return;

	workspace = clawt_agent_config_get_workspace(agent);
	if (workspace == NULL)
		return;

	/* Asked of the whole fleet, so once and not for each file. */
	follow = clawt_agent_config_follows_links(agent);

	files = clawt_workspace_files(&n);

	for (i = 0; i < n; i++) {
		g_autofree gchar *path = NULL;
		g_autofree gchar *subject = NULL;

		/* the loaders are generated from the org files; not history */
		if (files[i].generated)
			continue;
		if (only != NULL && g_strcmp0(only, files[i].name) != 0)
			continue;

		path = clawt_workspace_file_path(agent, files[i].name);
		subject = g_strdup_printf("%s/%s", clawt_agent_config_get_id(agent),
		                          files[i].name);
		clawt_revisions_record_below_later(
			self->revisions, "persona", subject, workspace, path,
			follow, author,
			self->revision_note);
	}
}

void
clawt_daemon_revisions_teardown(
	ClawtDaemon *self
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (observed == self) {
		clawt_config_set_save_observer(NULL, NULL);
		observed = NULL;
	}

	g_clear_object(&self->revisions);
	clawt_daemon_change_notes_teardown(self);
}

/* ── The current text of a subject ───────────────────────────────── */

/*
 * Where @kind/@subject lives now, for a diff against the present or a
 * restore.  NULL for a subject that no longer has a home: an agent or a
 * skill since removed.  @root is set for a file in an agent's workspace,
 * which is read and written below it by clawt_beneath_*().
 */
static gchar *
current_path(
	ClawtDaemon *self,
	const gchar *kind,
	const gchar *subject,
	gchar      **root,
	gboolean    *follow
){
	*root = NULL;
	*follow = FALSE;

	if (g_strcmp0(kind, "config") == 0)
		return g_strdup(self->config_path);

	if (g_strcmp0(kind, "persona") == 0) {
		g_auto(GStrv) parts = g_strsplit(subject, "/", 2);
		ClawtAgentConfig *agent;

		if (g_strv_length(parts) != 2)
			return NULL;

		agent = clawt_config_get_agent(self->config, parts[0]);
		if (agent == NULL)
			return NULL;

		*root = clawt_agent_config_get_workspace(agent);
		*follow = clawt_agent_config_follows_links(agent);

		return (*root != NULL) ? clawt_workspace_file_path(agent, parts[1])
		                       : NULL;
	}

	if (g_strcmp0(kind, "skill") == 0 && self->skills != NULL) {
		ClawtSkill *skill = clawt_skill_library_lookup(self->skills, subject);

		return (skill != NULL && clawt_skill_get_directory(skill) != NULL)
			? g_build_filename(clawt_skill_get_directory(skill), "SKILL.md",
			                   NULL)
			: NULL;
	}

	return NULL;
}

/*
 * Puts @text, revision @id of @kind @subject, back through the path an
 * edit would take.  A config is written on the config's writer thread
 * and taken up once it lands (VENTURE #252); a persona file or a skill
 * is small, and written here as an edit of either is.
 */
static gboolean
restore_text(
	ClawtDaemon  *self,
	gint64        id,
	const gchar  *text,
	const gchar  *kind,
	const gchar  *subject,
	GError      **error
){
	g_autofree gchar *path = NULL;
	g_autofree gchar *root = NULL;
	gboolean follow = FALSE;
	g_autofree gchar *note = g_strdup_printf("restored from revision %"
	                                         G_GINT64_FORMAT, id);
	gboolean done = FALSE;

	path = current_path(self, kind, subject, &root, &follow);

	if (path == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "%s %s no longer exists to be restored into", kind,
		            subject);
		return FALSE;
	}

	if (g_strcmp0(kind, "config") == 0) {
		/*
		 * Parsed before it is written: a revision that no longer loads
		 * (a key this build refuses) must not replace a config that does.
		 * Then the version is kept with the restore's note and the
		 * person's name when the save lands, and the reload after it
		 * reads the text it wrote.
		 */
		g_autoptr(ClawtConfig) check = NULL;
		g_autofree gchar *now = clawt_config_to_string(self->config);
		g_autofree gchar *whole = NULL;
		gboolean saved;

		/*
		 * The secrets the history left out come from the configuration
		 * in force: written as kept, the version's "[REDACTED]" replaced
		 * a live token and the restore reported success.
		 */
		whole = clawt_revisions_fill_redacted(text,
		                                      now != NULL ? now : "", error);
		if (whole == NULL)
			return FALSE;

		check = clawt_config_load_from_string(whole, error);
		if (check == NULL)
			return FALSE;

		/*
		 * Nor one whose agents would not render with it (VENTURE #731):
		 * refused here, naming them, with nothing saved.
		 */
		if (!clawt_daemon_config_renders(self, check, error))
			return FALSE;

		clawt_change_actor_push("user", NULL);
		saved = clawt_config_save_text(self->config, whole, note, error);
		clawt_change_actor_pop();

		return saved && clawt_daemon_reload_after_save(self, NULL, NULL,
		                                               NULL, error);
	}

	self->revision_author = "user";
	self->revision_note = note;

	if (g_strcmp0(kind, "persona") == 0) {
		if (clawt_beneath_write(root, path, follow, text, -1, 0600, error)) {
			clawt_revisions_record_below_later(self->revisions, "persona",
			                                   subject, root, path, follow,
			                                   "user", self->revision_note);
			done = TRUE;
		}
	} else {
		g_autoptr(ClawtSkill) parsed = clawt_skill_parse(text, -1, subject,
		                                                 error);

		done = parsed != NULL &&
		       clawt_skill_library_replace(self->skills, subject,
		           clawt_skill_get_description(parsed),
		           clawt_skill_get_body(parsed), error) != NULL;
	}

	self->revision_author = NULL;
	self->revision_note = NULL;

	return done;
}

/*
 * The same, reading the revision here: for a request with nobody to
 * answer later, once every record queued before it has been kept.
 */
static gboolean
restore(
	ClawtDaemon  *self,
	gint64        id,
	GError      **error
){
	g_autofree gchar *kind = NULL;
	g_autofree gchar *subject = NULL;
	g_autofree gchar *text = NULL;

	clawt_revisions_flush(self->revisions);
	text = clawt_revisions_get(self->revisions, id, &kind, &subject);

	if (text == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "there is no revision %" G_GINT64_FORMAT, id);
		return FALSE;
	}

	return restore_text(self, id, text, kind, subject, error);
}

/* ── IPC ─────────────────────────────────────────────────────────── */

/*
 * A revision id, as a number or as the string every client's payload
 * builder makes of it.
 */
static gint64
payload_id(
	JsonObject  *payload,
	const gchar *key
){
	const gchar *text = clawt_ipc_payload_string(payload, key);

	if (text != NULL)
		return g_ascii_strtoll(text, NULL, 10);

	return clawt_ipc_payload_int(payload, key, 0);
}

/*
 * An id somebody typed that is not a number is refused, not read as the
 * number it starts with: "1x" restored version 1.
 */
static gboolean
check_id(
	JsonObject   *payload,
	const gchar  *key,
	GError      **error
){
	const gchar *text = clawt_ipc_payload_string(payload, key);

	if (text == NULL || g_ascii_string_to_signed(text, 10, 0, G_MAXINT64,
	                                             NULL, NULL))
		return TRUE;

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
	            "'%s' is not the number of a version", text);
	return FALSE;
}

/* ── Reading the history on the store's thread (VENTURE #247) ──── */

typedef enum {
	READ_LIST,
	READ_SHOW,
	READ_DIFF,       /* two revisions, or the first half of one against now */
	READ_DIFF_NOW    /* the second half: the file as it is now */
} ReadOp;

typedef struct {
	ReadOp  op;
	gchar  *kind;
	gchar  *subject;
	guint   limit;
	gint64  id;       /* show; diff's `from` */
	gint64  to;       /* diff: 0 for "now" */
	gchar  *before;   /* READ_DIFF_NOW: the older text */
	gchar  *path;     /* READ_DIFF_NOW: where it lives now, or NULL */
	gchar  *root;     /* and the agent-writable directory it is in, or NULL */
	gboolean follow;
	gboolean unknown; /* list: nothing here is called @subject now */
} RevisionRead;

static void
revision_read_free(gpointer data)
{
	RevisionRead *read = data;

	g_free(read->kind);
	g_free(read->subject);
	g_free(read->before);
	g_free(read->path);
	g_free(read->root);
	g_free(read);
}

/* One string member, skipped when NULL. */
static void
add_member(
	JsonBuilder *builder,
	const gchar *name,
	const gchar *value
){
	if (value == NULL)
		return;

	json_builder_set_member_name(builder, name);
	json_builder_add_string_value(builder, value);
}

/*
 * The reply's payload, made on the store's thread.  READ_DIFF against
 * now stops half way: it hands back the older text with its kind and
 * subject, because where the subject lives now is the daemon's to say.
 */
static JsonNode *
run_revision_read(
	ClawtRevisions  *revisions,
	gpointer         data,
	GError         **error
){
	RevisionRead *read = data;
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autofree gchar *what = NULL;
	g_autofree gchar *subject = NULL;
	g_autofree gchar *text = NULL;

	json_builder_begin_object(builder);

	switch (read->op) {
	case READ_LIST: {
		JsonNode *found = clawt_revisions_list(revisions, read->kind,
		                                       read->subject, read->limit);

		/*
		 * An agent that was removed keeps its history, so a name nobody
		 * has now is refused only when nothing was kept under it either.
		 */
		if (read->unknown &&
		    json_array_get_length(json_node_get_array(found)) == 0) {
			json_node_unref(found);
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
			            "no versions of %s '%s' were kept, and there is no "
			            "%s called that%s", read->kind, read->subject,
			            read->kind,
			            g_strcmp0(read->kind, "persona") == 0
			                ? " (a persona file is <agent>/<file>)" : "");
			return NULL;
		}

		json_builder_set_member_name(builder, "revisions");
		json_builder_add_value(builder, found);
		break;
	}

	case READ_SHOW:
		text = clawt_revisions_get(revisions, read->id, &what, &subject);
		if (text == NULL) {
			g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
			                    "no such revision");
			return NULL;
		}
		json_builder_set_member_name(builder, "id");
		json_builder_add_int_value(builder, read->id);
		add_member(builder, "kind", what);
		add_member(builder, "subject", subject);
		add_member(builder, "text", text);
		break;

	case READ_DIFF: {
		g_autofree gchar *after = NULL;
		g_autofree gchar *to_kind = NULL;
		g_autofree gchar *to_subject = NULL;
		g_autofree gchar *label_before = NULL;
		g_autofree gchar *label_after = NULL;
		g_autofree gchar *diff = NULL;

		text = clawt_revisions_get(revisions, read->id, &what, &subject);
		if (text == NULL) {
			g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
			                    "no such revision");
			return NULL;
		}

		/* Against now: the daemon finds the file, then READ_DIFF_NOW. */
		if (read->to <= 0) {
			json_builder_set_member_name(builder, "now");
			json_builder_add_boolean_value(builder, TRUE);
			add_member(builder, "kind", what);
			add_member(builder, "subject", subject);
			add_member(builder, "before", text);
			break;
		}

		after = clawt_revisions_get(revisions, read->to, &to_kind,
		                            &to_subject);
		if (after == NULL || g_strcmp0(to_kind, what) != 0 ||
		    g_strcmp0(to_subject, subject) != 0) {
			g_set_error_literal(error, CLAWT_ERROR,
			                    CLAWT_ERROR_INVALID_ARGUMENT,
			                    "both revisions must be of the same thing");
			return NULL;
		}

		label_before = g_strdup_printf("%s (revision %" G_GINT64_FORMAT ")",
		                               subject, read->id);
		label_after = g_strdup_printf("%s (revision %" G_GINT64_FORMAT ")",
		                              subject, read->to);
		diff = clawt_revisions_diff(text, after, label_before, label_after);
		add_member(builder, "diff", diff);
		break;
	}

	case READ_DIFF_NOW: {
		g_autofree gchar *after = NULL;
		g_autofree gchar *label_before = NULL;
		g_autofree gchar *label_after = NULL;
		g_autofree gchar *diff = NULL;

		/* A subject with no home now, or no file: diffed against empty. */
		if (read->path == NULL ||
		    !(read->root != NULL
		          ? clawt_beneath_read(read->root, read->path, read->follow,
		                               CLAWT_BENEATH_TEXT_MAX, &after, NULL,
		                               NULL)
		          : g_file_get_contents(read->path, &after, NULL, NULL)))
			after = g_strdup("");

		label_before = g_strdup_printf("%s (revision %" G_GINT64_FORMAT ")",
		                               read->subject, read->id);
		label_after = g_strdup_printf("%s (now)", read->subject);
		diff = clawt_revisions_diff(read->before, after, label_before,
		                            label_after);
		add_member(builder, "diff", diff);
		break;
	}
	}

	json_builder_end_object(builder);

	return json_builder_get_root(builder);
}

typedef struct {
	ClawtDaemon     *daemon;   /* owned */
	ClawtIpcPending *pending;
	RevisionRead    *read;     /* borrowed: the job owns it */
} ReadReply;

static void on_revision_read(GObject *source, GAsyncResult *result,
                             gpointer user_data);

/*
 * The second half of a diff against now: where the subject lives is
 * found here, on the main thread, from the daemon's own state; the file
 * is read on the store's thread.
 */
static void
diff_against_now(
	ReadReply  *reply,
	JsonObject *half,
	gint64      from
){
	RevisionRead *now = g_new0(RevisionRead, 1);

	now->op = READ_DIFF_NOW;
	now->id = from;
	now->subject = g_strdup(json_object_get_string_member_with_default(
		half, "subject", ""));
	now->before = g_strdup(json_object_get_string_member_with_default(
		half, "before", ""));
	now->path = current_path(reply->daemon,
		json_object_get_string_member_with_default(half, "kind", NULL),
		now->subject, &now->root, &now->follow);

	clawt_revisions_run_async(reply->daemon->revisions, run_revision_read,
	                          now, revision_read_free, NULL,
	                          on_revision_read, reply);
}

static void
on_revision_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ReadReply *reply = user_data;
	JsonNode *request = clawt_ipc_pending_get_request(reply->pending);
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GError) error = NULL;
	JsonObject *object;

	(void)source;

	if (reply->daemon->revisions == NULL) {
		clawt_ipc_pending_respond(reply->pending,
			clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
			                    "the history has closed"));
		goto done;
	}

	node = clawt_revisions_run_finish(reply->daemon->revisions, result,
	                                  &error);

	if (node == NULL) {
		clawt_ipc_pending_respond(reply->pending,
			clawt_ipc_error_new(request,
			                    error != NULL ? error->code
			                                  : CLAWT_ERROR_FAILED,
			                    error != NULL ? error->message
			                                  : "no answer"));
		goto done;
	}

	object = json_node_get_object(node);

	if (json_object_get_boolean_member_with_default(object, "now", FALSE)) {
		diff_against_now(reply, object,
		                 payload_id(clawt_ipc_frame_get_payload(request),
		                            "from"));
		return;
	}

	clawt_ipc_pending_respond(reply->pending,
	                          clawt_ipc_response_new(request,
	                                                 g_steal_pointer(&node)));

done:
	g_object_unref(reply->daemon);
	g_free(reply);
}

/*
 * revision.list, revision.show and revision.diff: read on the store's
 * own thread, after every record queued before them, and answered with
 * a deferred reply.  In-process, with nobody to answer later, the queue
 * is waited for and the same work done here.
 */
static JsonNode *
read_revisions(
	ClawtDaemon *self,
	const gchar *kind,
	JsonNode    *request,
	JsonObject  *payload
){
	RevisionRead *read = g_new0(RevisionRead, 1);
	ClawtIpcPending *pending = NULL;
	ReadReply *reply;

	if (g_strcmp0(kind, "revision.list") == 0) {
		read->op = READ_LIST;
		read->kind = g_strdup(clawt_ipc_payload_string(payload, "kind"));
		read->subject = g_strdup(clawt_ipc_payload_string(payload,
		                                                  "subject"));
		read->limit = (guint)MAX(payload_id(payload, "limit"), 0);

		if (read->kind != NULL && read->subject != NULL &&
		    g_strcmp0(read->kind, "config") != 0) {
			g_autofree gchar *root = NULL;
			g_autofree gchar *path = NULL;
			gboolean follow = FALSE;

			path = current_path(self, read->kind, read->subject, &root,
			                    &follow);
			read->unknown = (path == NULL);
		}
	} else if (g_strcmp0(kind, "revision.show") == 0) {
		read->op = READ_SHOW;
		read->id = payload_id(payload, "id");
	} else {
		read->op = READ_DIFF;
		read->id = payload_id(payload, "from");
		read->to = payload_id(payload, "to");
	}

	if (self->ipc_server != NULL &&
	    clawt_ipc_server_can_defer(self->ipc_server))
		pending = clawt_ipc_server_defer(self->ipc_server, request);

	if (pending == NULL) {
		g_autoptr(GError) error = NULL;
		g_autoptr(JsonNode) node = NULL;

		clawt_revisions_flush(self->revisions);
		node = run_revision_read(self->revisions, read, &error);

		if (node != NULL &&
		    json_object_get_boolean_member_with_default(
		        json_node_get_object(node), "now", FALSE)) {
			JsonObject *half = json_node_get_object(node);
			RevisionRead now = { 0 };

			/* Copied: @node, which holds them, is replaced below. */
			now.op = READ_DIFF_NOW;
			now.id = read->id;
			now.subject = g_strdup(json_object_get_string_member(half,
			                                                     "subject"));
			now.before = g_strdup(json_object_get_string_member(half,
			                                                    "before"));
			now.path = current_path(self,
			    json_object_get_string_member(half, "kind"), now.subject,
			    &now.root, &now.follow);
			g_clear_pointer(&node, json_node_unref);
			node = run_revision_read(self->revisions, &now, &error);
			g_free(now.subject);
			g_free(now.before);
			g_free(now.path);
			g_free(now.root);
		}

		revision_read_free(read);

		if (node == NULL)
			return clawt_ipc_error_new(request,
			                           error != NULL ? error->code
			                                         : CLAWT_ERROR_FAILED,
			                           error != NULL ? error->message
			                                         : "no answer");

		return clawt_ipc_response_new(request, g_steal_pointer(&node));
	}

	reply = g_new0(ReadReply, 1);
	reply->daemon = g_object_ref(self);
	reply->pending = pending;
	reply->read = read;
	clawt_revisions_run_async(self->revisions, run_revision_read, read,
	                          revision_read_free, NULL, on_revision_read,
	                          reply);
	return NULL;
}

/* A restore waiting for the version it puts back (VENTURE #252). */
typedef struct {
	ClawtDaemon     *daemon;   /* owned */
	ClawtIpcPending *pending;
	gint64           id;
} RestoreReply;

/*
 * The version, read on the history's thread: put back here, in a save
 * scope of its own -- this runs outside the request -- and answered once
 * its write has landed.
 */
static void
on_restore_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	RestoreReply *reply = user_data;
	ClawtDaemon *self = reply->daemon;
	JsonNode *request = clawt_ipc_pending_get_request(reply->pending);
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonBuilder) builder = NULL;
	ClawtDaemonSaving *saving;
	JsonObject *read;

	(void)source;

	if (self->revisions == NULL) {
		clawt_ipc_pending_respond(reply->pending,
			clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
			                    "the history has closed"));
		goto done;
	}

	node = clawt_revisions_run_finish(self->revisions, result, &error);

	if (node == NULL) {
		clawt_ipc_pending_respond(reply->pending,
			clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
			                    error != NULL ? error->message
			                                  : "no such revision"));
		goto done;
	}

	read = json_node_get_object(node);
	saving = clawt_daemon_saving_begin(self);

	if (!restore_text(self, reply->id,
	        json_object_get_string_member_with_default(read, "text", ""),
	        json_object_get_string_member_with_default(read, "kind", ""),
	        json_object_get_string_member_with_default(read, "subject", ""),
	        &error)) {
		clawt_daemon_saving_end(self, saving, NULL, NULL, NULL);
		clawt_ipc_pending_respond(reply->pending,
			clawt_ipc_error_new(request, error->code, error->message));
		goto done;
	}

	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "restored");
	json_builder_add_int_value(builder, reply->id);
	json_builder_end_object(builder);

	clawt_daemon_saving_end_respond(self, saving, reply->pending,
		clawt_ipc_response_new(request, json_builder_get_root(builder)),
		NULL);

done:
	g_object_unref(reply->daemon);
	g_free(reply);
}

JsonNode *
clawt_daemon_handle_revision(
	ClawtDaemon  *self,
	const gchar  *kind,
	JsonNode     *request,
	JsonObject   *payload,
	gboolean     *handled
){
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(GError) error = NULL;

	if (!g_str_has_prefix(kind, "revision.")) {
		*handled = FALSE;
		return NULL;
	}

	*handled = TRUE;

	if (self->revisions == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
		                           "no history is kept: revisions.db could "
		                           "not be opened");

	{
		const gchar *what = clawt_ipc_payload_string(payload, "kind");
		g_autoptr(GError) wrong = NULL;

		if (what != NULL && !clawt_revisions_is_kind(what)) {
			g_autofree gchar *text = g_strdup_printf(
				"no versions are kept of '%s': it is config, persona or "
				"skill", what);

			return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
			                           text);
		}

		if (!check_id(payload, "id", &wrong) ||
		    !check_id(payload, "from", &wrong) ||
		    !check_id(payload, "to", &wrong))
			return clawt_ipc_error_new(request, wrong->code, wrong->message);
	}

	if (g_strcmp0(kind, "revision.list") == 0 ||
	    g_strcmp0(kind, "revision.show") == 0 ||
	    g_strcmp0(kind, "revision.diff") == 0)
		return read_revisions(self, kind, request, payload);

	if (g_strcmp0(kind, "revision.restore") == 0) {
		gint64 id = payload_id(payload, "id");
		ClawtIpcPending *pending = NULL;

		/*
		 * The version read on the history's thread, after every record
		 * queued before it, and put back when it arrives (VENTURE #252);
		 * answered once the write it makes has landed.
		 */
		if (self->ipc_server != NULL &&
		    clawt_ipc_server_can_defer(self->ipc_server))
			pending = clawt_ipc_server_defer(self->ipc_server, request);

		if (pending != NULL) {
			RevisionRead *read = g_new0(RevisionRead, 1);
			RestoreReply *reply = g_new0(RestoreReply, 1);

			read->op = READ_SHOW;
			read->id = id;
			reply->daemon = g_object_ref(self);
			reply->pending = pending;
			reply->id = id;
			clawt_revisions_run_async(self->revisions, run_revision_read,
			                          read, revision_read_free, NULL,
			                          on_restore_read, reply);
			return NULL;
		}

		if (!restore(self, id, &error))
			return clawt_ipc_error_new(request, error->code, error->message);

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "restored");
		json_builder_add_int_value(builder, id);
		json_builder_end_object(builder);

		return clawt_ipc_response_new(request, json_builder_get_root(builder));
	}

	*handled = FALSE;
	return NULL;
}
