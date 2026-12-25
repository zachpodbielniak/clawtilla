/*
 * clawt-revisions.c - Every version of what shapes the fleet
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include <sqlite3.h>
#include <yaml.h>
#include <yaml-glib.h>
#include <string.h>

#include "clawtilla.h"
#include "config/clawt-revisions.h"

static const gchar SCHEMA_SQL[] =
    "CREATE TABLE IF NOT EXISTS revisions ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  kind TEXT NOT NULL,"
    "  subject TEXT NOT NULL,"
    "  at INTEGER NOT NULL,"
    "  author TEXT,"
    "  note TEXT,"
    "  text TEXT NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS revisions_subject "
    "  ON revisions(kind, subject, id);"
    "CREATE TABLE IF NOT EXISTS skill_test_runs ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  skill TEXT NOT NULL,"
    "  test TEXT NOT NULL,"
    "  revision INTEGER NOT NULL DEFAULT 0,"
    "  agent TEXT,"
    "  task_id TEXT,"
    "  at INTEGER NOT NULL,"
    "  state TEXT NOT NULL,"
    "  detail TEXT"
    ");"
    "CREATE INDEX IF NOT EXISTS skill_test_runs_skill "
    "  ON skill_test_runs(skill, test, id);"
    "CREATE INDEX IF NOT EXISTS skill_test_runs_task "
    "  ON skill_test_runs(task_id);";

struct _ClawtRevisions {
    GObject      parent_instance;
    sqlite3     *db;

    /*
     * One thread of its own (VENTURE #247): records and the IPC reads
     * run there in the order they were asked for, so nothing the daemon
     * keeps here is written or read on the main loop.  @lock is held for
     * every use of @db, the worker's and the remaining synchronous
     * callers' (a restore, the skill test runs, the tests) alike.
     */
    GThreadPool *worker;
    GMutex       lock;
    GMutex       idle_lock;
    GCond        idle_cond;
    guint        queued;
    guint        delay_ms;   /* each job, for the tests */

    /* under @idle_lock */
    guint        keep;       /* versions of a subject; 0 = every one */
    GHashTable  *asked;      /* "kind subject" -> Asked */
};

/*
 * How many different versions of one subject have been asked for.  A
 * record that already has @keep later ones behind it would be pruned as
 * soon as they were written, so it is not written: ten thousand quick
 * saves otherwise had to be read, redacted and stored one by one before
 * the daemon could exit.
 */
typedef struct {
    guint64 versions;
    guint   last;            /* a hash of the last text */
} Asked;

G_DEFINE_FINAL_TYPE(ClawtRevisions, clawt_revisions, G_TYPE_OBJECT)

static void
clawt_revisions_finalize(GObject *object)
{
    ClawtRevisions *self = CLAWT_REVISIONS(object);

    /*
     * Every job still queued runs first: a record asked for before the
     * store went away is still kept.  Jobs hold no reference, so this
     * never runs on the worker itself.
     */
    if (self->worker != NULL)
        g_thread_pool_free(g_steal_pointer(&self->worker), FALSE, TRUE);

    g_clear_pointer(&self->db, sqlite3_close);
    g_clear_pointer(&self->asked, g_hash_table_unref);
    g_mutex_clear(&self->lock);
    g_mutex_clear(&self->idle_lock);
    g_cond_clear(&self->idle_cond);

    G_OBJECT_CLASS(clawt_revisions_parent_class)->finalize(object);
}

static void
clawt_revisions_class_init(ClawtRevisionsClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = clawt_revisions_finalize;
}

static void run_job(gpointer data, gpointer user_data);

static void
clawt_revisions_init(ClawtRevisions *self)
{
    g_mutex_init(&self->lock);
    g_mutex_init(&self->idle_lock);
    g_cond_init(&self->idle_cond);
    self->asked = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                        g_free);
    self->worker = g_thread_pool_new(run_job, self, 1, FALSE, NULL);
}

ClawtRevisions *
clawt_revisions_new(const gchar *path, GError **error)
{
    g_autoptr(ClawtRevisions) self = NULL;
    g_autofree gchar *dir = NULL;

    g_return_val_if_fail(path != NULL, NULL);

    dir = g_path_get_dirname(path);
    if (!clawt_ensure_dir(dir, 0700, error))
        return NULL;

    self = g_object_new(CLAWT_TYPE_REVISIONS, NULL);

    if (sqlite3_open(path, &self->db) != SQLITE_OK) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "cannot open %s: %s", path, sqlite3_errmsg(self->db));
        return NULL;
    }

    sqlite3_busy_timeout(self->db, 2000);
    sqlite3_exec(self->db, "PRAGMA journal_mode=WAL;", NULL, NULL, NULL);
    /*
     * WAL alone still fsync()s every commit: synchronous stays FULL until
     * it is set.  NORMAL, as the task store does -- a commit then syncs
     * only at a checkpoint (tests/test-store-sync.c).  Recorded on the
     * store's own thread since 0.83.8, but a restore still reads here.
     */
    sqlite3_exec(self->db, "PRAGMA synchronous=NORMAL;", NULL, NULL, NULL);

    if (sqlite3_exec(self->db, SCHEMA_SQL, NULL, NULL, NULL) != SQLITE_OK) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "cannot create the revisions table: %s",
                    sqlite3_errmsg(self->db));
        return NULL;
    }

    return (ClawtRevisions *)g_steal_pointer(&self);
}

/* ── What a config revision keeps (VENTURE #736) ─────────────────── */

/*
 * A config revision used to be the text through clawt_redact_secrets(),
 * which works on lines and knows nothing of YAML: it took whatever
 * followed `access_token:` as the secret, so `{file: x}` became
 * `{[REDACTED]` and a block `file: x` became `[REDACTED] x`.  The value
 * there is a reference -- a file name, a variable -- never the secret,
 * and the version it left did not parse, so it could not be restored.
 *
 * So the config is read as YAML (libyaml's events carry each scalar's
 * position) and only scalar values are replaced, in place, with a quoted
 * "[REDACTED]": every other byte of the text, comments and layout
 * included, is kept.  A value is replaced when
 *
 *   - its key is a credential by clawt_change_key_is_credential() -- the
 *     schema's SECRET type, or a credential-shaped name, the rule fleet
 *     export strips by -- and it is a scalar that is not a reference: a
 *     SECRET key's bare string and a `*_file` key's value name a file or
 *     variable and are kept, any other credential-named scalar is a
 *     value; or
 *   - it looks like a credential wherever it is (clawt_redact_secrets()
 *     would change it): a key pasted under env:, a token where a
 *     reference belongs.
 *
 * A reference mapping (`{file: x}`, `{env: X}`, `{command: ...}`) is
 * walked like any other, so its locator stays unless it is itself
 * token-shaped.  A text that is not YAML falls back to the line rule:
 * it would not have parsed anyway.
 */

typedef struct {
	gboolean  mapping;    /* else a sequence */
	gboolean  want_key;   /* mapping: the next scalar is a key */
	gchar    *key;        /* mapping: the key whose value is next */
} RedactFrame;

typedef struct {
	gsize start;   /* byte offsets in the text */
	gsize end;
} RedactSpan;

static void
redact_frame_free(
	gpointer data
){
	RedactFrame *frame = data;

	g_free(frame->key);
	g_free(frame);
}

/* The schema path of @frames' innermost key: mapping keys, joined. */
static gchar *
redact_path(
	GPtrArray *frames
){
	GString *path = g_string_new(NULL);
	guint i;

	for (i = 0; i < frames->len; i++) {
		RedactFrame *frame = g_ptr_array_index(frames, i);

		if (!frame->mapping || frame->key == NULL)
			continue;
		if (path->len > 0)
			g_string_append_c(path, '.');
		g_string_append(path, frame->key);
	}

	return g_string_free(path, FALSE);
}

/* Whether the scalar @value, the value of @key at @path, is kept out. */
static gboolean
redact_value(
	const gchar *path,
	const gchar *key,
	const gchar *value
){
	g_autofree gchar *scrubbed = NULL;

	if (value == NULL || *value == '\0')
		return FALSE;

	scrubbed = clawt_redact_secrets(value);
	if (g_strcmp0(scrubbed, value) != 0)
		return TRUE;

	if (path == NULL || key == NULL ||
	    !clawt_change_key_is_credential(path, key))
		return FALSE;

	/* A reference: a file in the secrets directory, a path, a variable. */
	{
		g_autofree gchar *folded = g_ascii_strdown(key, -1);

		if (g_str_has_suffix(folded, "_file"))
			return FALSE;
	}
	{
		const ClawtSchemaEntry *entry = clawt_config_schema_lookup(path);

		if (entry != NULL && entry->type == CLAWT_SCHEMA_SECRET)
			return FALSE;
	}

	return TRUE;
}

/* The byte offset of character @index in @text (libyaml counts both). */
static gsize
redact_offset(
	const gchar *text,
	gsize        length,
	gsize        index,
	gboolean     ascii
){
	const gchar *at;

	if (ascii)
		return MIN(index, length);

	at = g_utf8_offset_to_pointer(text, (glong)index);
	return MIN((gsize)(at - text), length);
}

/* NULL when @text is not YAML libyaml can read whole. */
static gchar *
redact_config_text(
	const gchar *text
){
	yaml_parser_t parser;
	g_autoptr(GPtrArray) frames = g_ptr_array_new_with_free_func(
		redact_frame_free);
	g_autoptr(GArray) spans = g_array_new(FALSE, FALSE, sizeof(RedactSpan));
	gsize length = strlen(text);
	gboolean ascii = TRUE;
	gboolean done = FALSE;
	gboolean failed = FALSE;
	GString *out;
	gsize copied = 0;
	gsize i;

	if (!g_utf8_validate(text, (gssize)length, NULL))
		return NULL;
	for (i = 0; i < length && ascii; i++)
		ascii = ((guchar)text[i] < 0x80);

	if (!yaml_parser_initialize(&parser))
		return NULL;
	yaml_parser_set_input_string(&parser, (const guchar *)text, length);

	while (!done && !failed) {
		yaml_event_t event;
		RedactFrame *top;

		if (!yaml_parser_parse(&parser, &event)) {
			failed = TRUE;
			break;
		}

		top = frames->len > 0
			? g_ptr_array_index(frames, frames->len - 1) : NULL;

		switch (event.type) {
		case YAML_MAPPING_START_EVENT:
		case YAML_SEQUENCE_START_EVENT: {
			RedactFrame *frame = g_new0(RedactFrame, 1);

			frame->mapping = (event.type == YAML_MAPPING_START_EVENT);
			frame->want_key = TRUE;
			g_ptr_array_add(frames, frame);
			break;
		}

		case YAML_MAPPING_END_EVENT:
		case YAML_SEQUENCE_END_EVENT:
			if (frames->len > 0)
				g_ptr_array_set_size(frames, frames->len - 1);
			top = frames->len > 0
				? g_ptr_array_index(frames, frames->len - 1) : NULL;
			/* the collection was a value: the next scalar is a key */
			if (top != NULL && top->mapping) {
				g_clear_pointer(&top->key, g_free);
				top->want_key = TRUE;
			}
			break;

		case YAML_SCALAR_EVENT: {
			const gchar *value = (const gchar *)event.data.scalar.value;

			if (top != NULL && top->mapping && top->want_key) {
				g_free(top->key);
				top->key = g_strdup(value);
				top->want_key = FALSE;
				break;
			}

			{
				g_autofree gchar *path = (top != NULL && top->mapping)
					? redact_path(frames) : NULL;
				const gchar *key = (top != NULL && top->mapping)
					? top->key : NULL;

				if (redact_value(path, key, value)) {
					RedactSpan span;

					span.start = redact_offset(text, length,
						event.start_mark.index, ascii);
					span.end = redact_offset(text, length,
						event.end_mark.index, ascii);
					/*
					 * A block scalar ends after its last line
					 * break, and that break is what separates it
					 * from the next key: it is kept, or the version
					 * reads `"[REDACTED]"    model:` and no longer
					 * loads.  Blank lines below the block stay as well.
					 */
					while (span.end > span.start &&
					       (text[span.end - 1] == '\n' ||
					        text[span.end - 1] == '\r' ||
					        text[span.end - 1] == ' '))
						span.end--;
					if (span.end > span.start)
						g_array_append_val(spans, span);
				}
			}

			if (top != NULL && top->mapping) {
				g_clear_pointer(&top->key, g_free);
				top->want_key = TRUE;
			}
			break;
		}

		case YAML_ALIAS_EVENT:
			if (top != NULL && top->mapping) {
				if (top->want_key) {
					top->want_key = FALSE;
				} else {
					g_clear_pointer(&top->key, g_free);
					top->want_key = TRUE;
				}
			}
			break;

		case YAML_STREAM_END_EVENT:
			done = TRUE;
			break;

		case YAML_NO_EVENT:
		case YAML_STREAM_START_EVENT:
		case YAML_DOCUMENT_START_EVENT:
		case YAML_DOCUMENT_END_EVENT:
			break;
		}

		yaml_event_delete(&event);
	}

	yaml_parser_delete(&parser);

	if (failed)
		return NULL;

	/* Spans arrive in document order and never overlap. */
	out = g_string_sized_new(length);
	for (i = 0; i < spans->len; i++) {
		RedactSpan *span = &g_array_index(spans, RedactSpan, i);

		if (span->start < copied)
			continue;
		g_string_append_len(out, text + copied,
		                    (gssize)(span->start - copied));
		g_string_append(out, "\"[REDACTED]\"");
		copied = span->end;
	}
	g_string_append_len(out, text + copied, (gssize)(length - copied));

	return g_string_free(out, FALSE);
}

/* What a revision of @kind keeps of @text. */
static gchar *
revision_text(
	const gchar *kind,
	const gchar *text
){
	gchar *kept;

	if (g_strcmp0(kind, "config") != 0)
		return g_strdup(text);

	kept = redact_config_text(text);

	return kept != NULL ? kept : clawt_redact_secrets(text);
}

/* ── Putting a redacted version back ─────────────────────────────── */

/* What stands where a value was: ours, or the line rule's inside a text. */
static gboolean
is_redacted(
	YamlNode *node
){
	const gchar *text;

	if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SCALAR)
		return FALSE;

	text = yaml_node_get_string(node);
	return text != NULL && strstr(text, "[REDACTED") != NULL;
}

/* The `id`, else the `name`, a list entry goes by; NULL for neither. */
static const gchar *
entry_label(
	YamlNode *node
){
	YamlMapping *mapping;
	YamlNode *label;

	if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
		return NULL;

	mapping = yaml_node_get_mapping(node);
	label = yaml_mapping_get_member(mapping, "id");
	if (label == NULL)
		label = yaml_mapping_get_member(mapping, "name");
	if (label == NULL || yaml_node_get_node_type(label) != YAML_NODE_SCALAR)
		return NULL;

	return yaml_node_get_string(label);
}

/*
 * The element of @current that @element, the @index-th of a list of
 * @length, was: by its label, or by its place when it has none and the
 * list has not changed length.
 */
static YamlNode *
matching_element(
	YamlNode *current,
	YamlNode *element,
	guint     index,
	guint     length
){
	const gchar *label = entry_label(element);
	YamlSequence *list;
	guint i;

	if (current == NULL ||
	    yaml_node_get_node_type(current) != YAML_NODE_SEQUENCE)
		return NULL;

	list = yaml_node_get_sequence(current);

	if (label == NULL)
		return yaml_sequence_get_length(list) == length
			? yaml_sequence_get_element(list, index) : NULL;

	for (i = 0; i < yaml_sequence_get_length(list); i++) {
		YamlNode *other = yaml_sequence_get_element(list, i);

		if (g_strcmp0(entry_label(other), label) == 0)
			return other;
	}

	return NULL;
}

/* Gives @node the comments of @from. */
static void
copy_comments(
	YamlNode *node,
	YamlNode *from
){
	yaml_node_set_leading_comments(node,
		yaml_node_get_leading_comments(from));
	yaml_node_set_trailing_comment(node,
		yaml_node_get_trailing_comment(from));
	yaml_node_set_foot_comments(node, yaml_node_get_foot_comments(from),
		yaml_node_get_foot_blank_before(from));
}

/* Gives the scalar @node the value of the scalar @from, comments kept. */
static void
take_scalar(
	YamlNode *node,
	YamlNode *from
){
	/* setting a value drops the comments with the old one */
	g_autoptr(YamlNode) was = yaml_node_copy(node);

	yaml_node_set_string(node, yaml_node_get_string(from));
	yaml_node_set_scalar_style(node, yaml_node_get_scalar_style(from));
	copy_comments(node, was);
}

/*
 * Fills @node, which is not itself redacted, from @current (NULL when the
 * configuration has nothing there), adding to @missing each key @current
 * cannot fill.  Returns how many were redacted.
 */
static guint
fill_node(
	YamlNode    *node,
	YamlNode    *current,
	const gchar *path,
	GPtrArray   *missing
){
	guint found = 0;

	if (yaml_node_get_node_type(node) == YAML_NODE_MAPPING) {
		YamlMapping *mapping = yaml_node_get_mapping(node);
		YamlMapping *now = (current != NULL &&
			yaml_node_get_node_type(current) == YAML_NODE_MAPPING)
			? yaml_node_get_mapping(current) : NULL;
		/* the names are the mapping's own, and a set keeps them */
		g_autoptr(GList) keys = yaml_mapping_get_members(mapping);
		GList *l;

		for (l = keys; l != NULL; l = l->next) {
			const gchar *key = l->data;
			YamlNode *member = yaml_mapping_get_member(mapping, key);
			YamlNode *value = now != NULL
				? yaml_mapping_get_member(now, key) : NULL;
			g_autofree gchar *child = *path != '\0'
				? g_strconcat(path, ".", key, NULL) : g_strdup(key);

			if (!is_redacted(member)) {
				found += fill_node(member, value, child, missing);
				continue;
			}

			found++;
			if (value == NULL ||
			    yaml_node_get_node_type(value) == YAML_NODE_NULL) {
				g_ptr_array_add(missing, g_steal_pointer(&child));
			} else if (yaml_node_get_node_type(value) == YAML_NODE_SCALAR) {
				take_scalar(member, value);
			} else {
				/* a literal then, a reference ({env: X}) now */
				g_autoptr(YamlNode) copy = yaml_node_copy(value);

				copy_comments(copy, member);
				yaml_mapping_set_member(mapping, key, copy);
			}
		}
	} else if (yaml_node_get_node_type(node) == YAML_NODE_SEQUENCE) {
		YamlSequence *list = yaml_node_get_sequence(node);
		guint length = yaml_sequence_get_length(list);
		guint i;

		for (i = 0; i < length; i++) {
			YamlNode *element = yaml_sequence_get_element(list, i);
			YamlNode *value = matching_element(current, element, i, length);
			const gchar *label = entry_label(element);
			g_autofree gchar *child = label != NULL
				? g_strdup_printf("%s[%s]", path, label)
				: g_strdup_printf("%s[%u]", path, i);

			if (!is_redacted(element)) {
				found += fill_node(element, value, child, missing);
				continue;
			}

			found++;
			if (value != NULL &&
			    yaml_node_get_node_type(value) == YAML_NODE_SCALAR)
				take_scalar(element, value);
			else
				g_ptr_array_add(missing, g_steal_pointer(&child));
		}
	}

	return found;
}

/* @text as a tree of its own, comments and all. */
static YamlNode *
config_tree(
	const gchar  *text,
	GError      **error
){
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlNode *root;

	yaml_parser_set_capture_comments(parser, TRUE);
	if (!yaml_parser_load_from_data(parser, text, -1, error))
		return NULL;

	root = yaml_parser_get_root(parser);
	return root != NULL ? yaml_node_copy(root) : yaml_node_new_null();
}

gchar *
clawt_revisions_fill_redacted(
	const gchar  *kept,
	const gchar  *current,
	GError      **error
){
	g_autoptr(YamlNode) root = NULL;
	g_autoptr(YamlNode) now = NULL;
	g_autoptr(YamlGenerator) generator = NULL;
	g_autoptr(GPtrArray) missing = g_ptr_array_new_with_free_func(g_free);

	g_return_val_if_fail(kept != NULL, NULL);
	g_return_val_if_fail(current != NULL, NULL);

	/* Nothing was taken out: put back byte for byte. */
	if (strstr(kept, "[REDACTED") == NULL)
		return g_strdup(kept);

	root = config_tree(kept, error);
	if (root == NULL)
		return NULL;
	now = config_tree(current, error);
	if (now == NULL)
		return NULL;

	/* The word in a comment or a key is not a value. */
	if (fill_node(root, now, "", missing) == 0)
		return g_strdup(kept);

	if (missing->len > 0) {
		g_autofree gchar *names = NULL;

		g_ptr_array_add(missing, NULL);
		names = g_strjoinv(", ", (gchar **)missing->pdata);
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "this version does not hold the value of %s: a secret "
		            "is left out of the history, and the configuration now "
		            "has none there to keep. Nothing was restored. Set it "
		            "in the configuration first and restore again, or copy "
		            "what you need out of the version by hand.", names);
		return NULL;
	}

	generator = yaml_generator_new();
	yaml_generator_set_emit_comments(generator, TRUE);
	yaml_generator_set_root(generator, root);

	return yaml_generator_to_data(generator, NULL, error);
}

/* The newest revision of a subject: its id and text, or 0. */
static gint64
newest(ClawtRevisions  *self,
       const gchar     *kind,
       const gchar     *subject,
       gchar          **out_text)
{
    sqlite3_stmt *stmt = NULL;
    gint64 id = 0;

    if (sqlite3_prepare_v2(self->db,
            "SELECT id, text FROM revisions WHERE kind = ? AND subject = ? "
            "ORDER BY id DESC LIMIT 1", -1, &stmt, NULL) != SQLITE_OK)
        return 0;

    sqlite3_bind_text(stmt, 1, kind, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, subject, -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) == SQLITE_ROW) {
        id = sqlite3_column_int64(stmt, 0);
        if (out_text != NULL)
            *out_text = g_strdup((const gchar *)sqlite3_column_text(stmt, 1));
    }

    sqlite3_finalize(stmt);

    return id;
}

static gint64
db_record(ClawtRevisions  *self,
                       const gchar     *kind,
                       const gchar     *subject,
                       const gchar     *text,
                       const gchar     *author,
                       const gchar     *note,
                       GError         **error)
{
    g_autofree gchar *kept = NULL;
    g_autofree gchar *last = NULL;
    sqlite3_stmt *stmt = NULL;
    gint64 last_id;
    gint64 id;

    g_return_val_if_fail(CLAWT_IS_REVISIONS(self), 0);
    g_return_val_if_fail(kind != NULL && subject != NULL, 0);

    if (text == NULL)
        text = "";

    if (strlen(text) > CLAWT_REVISIONS_MAX_BYTES) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "%s %s is larger than a revision keeps (%d bytes)",
                    kind, subject, CLAWT_REVISIONS_MAX_BYTES);
        return 0;
    }

    /*
     * A config's literal secret, if one slipped in, is not copied here;
     * its references and its shape are (VENTURE #736).
     */
    kept = revision_text(kind, text);

    last_id = newest(self, kind, subject, &last);

    if (last_id > 0 && g_strcmp0(last, kept) == 0)
        return last_id;

    if (sqlite3_prepare_v2(self->db,
            "INSERT INTO revisions (kind, subject, at, author, note, text) "
            "VALUES (?, ?, ?, ?, ?, ?)", -1, &stmt, NULL) != SQLITE_OK) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "cannot keep a revision: %s", sqlite3_errmsg(self->db));
        return 0;
    }

    sqlite3_bind_text(stmt, 1, kind, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, subject, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, g_get_real_time() / G_USEC_PER_SEC);
    sqlite3_bind_text(stmt, 4, author, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, note, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, kept, -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) != SQLITE_DONE) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "cannot keep a revision: %s", sqlite3_errmsg(self->db));
        sqlite3_finalize(stmt);
        return 0;
    }

    sqlite3_finalize(stmt);
    id = sqlite3_last_insert_rowid(self->db);

    return id;
}

static JsonNode *
db_list(ClawtRevisions *self,
                     const gchar    *kind,
                     const gchar    *subject,
                     guint           limit)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(GString) sql = g_string_new(
        "SELECT id, kind, subject, at, author, note, length(text) "
        "FROM revisions WHERE 1");
    sqlite3_stmt *stmt = NULL;
    gint bind = 1;

    g_return_val_if_fail(CLAWT_IS_REVISIONS(self), NULL);

    if (kind != NULL)
        g_string_append(sql, " AND kind = ?");
    if (subject != NULL)
        g_string_append(sql, " AND subject = ?");
    g_string_append(sql, " ORDER BY id DESC LIMIT ?");

    json_builder_begin_array(builder);

    if (sqlite3_prepare_v2(self->db, sql->str, -1, &stmt, NULL) == SQLITE_OK) {
        if (kind != NULL)
            sqlite3_bind_text(stmt, bind++, kind, -1, SQLITE_TRANSIENT);
        if (subject != NULL)
            sqlite3_bind_text(stmt, bind++, subject, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, bind, limit > 0 ? (gint)limit : 100);

        while (sqlite3_step(stmt) == SQLITE_ROW) {
            json_builder_begin_object(builder);
            json_builder_set_member_name(builder, "id");
            json_builder_add_int_value(builder, sqlite3_column_int64(stmt, 0));
            json_builder_set_member_name(builder, "kind");
            json_builder_add_string_value(builder,
                (const gchar *)sqlite3_column_text(stmt, 1));
            json_builder_set_member_name(builder, "subject");
            json_builder_add_string_value(builder,
                (const gchar *)sqlite3_column_text(stmt, 2));
            json_builder_set_member_name(builder, "at");
            json_builder_add_int_value(builder, sqlite3_column_int64(stmt, 3));
            if (sqlite3_column_type(stmt, 4) != SQLITE_NULL) {
                json_builder_set_member_name(builder, "author");
                json_builder_add_string_value(builder,
                    (const gchar *)sqlite3_column_text(stmt, 4));
            }
            if (sqlite3_column_type(stmt, 5) != SQLITE_NULL) {
                json_builder_set_member_name(builder, "note");
                json_builder_add_string_value(builder,
                    (const gchar *)sqlite3_column_text(stmt, 5));
            }
            json_builder_set_member_name(builder, "bytes");
            json_builder_add_int_value(builder, sqlite3_column_int64(stmt, 6));
            json_builder_end_object(builder);
        }

        sqlite3_finalize(stmt);
    }

    json_builder_end_array(builder);

    return json_builder_get_root(builder);
}

static gchar *
db_get(ClawtRevisions  *self,
                    gint64           id,
                    gchar          **out_kind,
                    gchar          **out_subject)
{
    sqlite3_stmt *stmt = NULL;
    gchar *text = NULL;

    g_return_val_if_fail(CLAWT_IS_REVISIONS(self), NULL);

    if (sqlite3_prepare_v2(self->db,
            "SELECT kind, subject, text FROM revisions WHERE id = ?", -1,
            &stmt, NULL) != SQLITE_OK)
        return NULL;

    sqlite3_bind_int64(stmt, 1, id);

    if (sqlite3_step(stmt) == SQLITE_ROW) {
        if (out_kind != NULL)
            *out_kind = g_strdup((const gchar *)sqlite3_column_text(stmt, 0));
        if (out_subject != NULL)
            *out_subject = g_strdup(
                (const gchar *)sqlite3_column_text(stmt, 1));
        text = g_strdup((const gchar *)sqlite3_column_text(stmt, 2));
    }

    sqlite3_finalize(stmt);

    return text;
}

static guint
db_prune(ClawtRevisions *self, guint keep)
{
    sqlite3_stmt *stmt = NULL;
    guint removed = 0;

    g_return_val_if_fail(CLAWT_IS_REVISIONS(self), 0);

    /* Everything but the newest @keep of each subject. */
    if (sqlite3_prepare_v2(self->db,
            "DELETE FROM revisions WHERE id IN ("
            "  SELECT id FROM (SELECT id, ROW_NUMBER() OVER "
            "    (PARTITION BY kind, subject ORDER BY id DESC) AS n "
            "    FROM revisions) WHERE n > ?)", -1, &stmt, NULL) != SQLITE_OK)
        return 0;

    sqlite3_bind_int(stmt, 1, (gint)MAX(keep, 1));

    if (sqlite3_step(stmt) == SQLITE_DONE)
        removed = (guint)sqlite3_changes(self->db);

    sqlite3_finalize(stmt);

    return removed;
}

/* ── The diff ────────────────────────────────────────────────────── */

/* Line by line: past this many cells of the comparison table, it says so. */
#define DIFF_MAX_CELLS (8 * 1024 * 1024)
#define DIFF_CONTEXT (3)

typedef struct {
    gchar op;      /* ' ', '-', '+' */
    guint a_line;  /* 0-based in before, for ' ' and '-' */
    guint b_line;  /* 0-based in after, for ' ' and '+' */
} DiffOp;

/* Lines without their newlines; a final newline makes no empty line. */
static gchar **
split_lines(const gchar *text, guint *out_n)
{
    gchar **lines = g_strsplit(text != NULL ? text : "", "\n", -1);
    guint n = g_strv_length(lines);

    if (n > 0 && *lines[n - 1] == '\0') {
        g_free(lines[n - 1]);
        lines[n - 1] = NULL;
        n--;
    }

    *out_n = n;
    return lines;
}

gchar *
clawt_revisions_diff(const gchar *before,
                     const gchar *after,
                     const gchar *label_before,
                     const gchar *label_after)
{
    g_auto(GStrv) a = NULL;
    g_auto(GStrv) b = NULL;
    g_autoptr(GArray) ops = NULL;
    g_autoptr(GString) out = NULL;
    g_autofree guint32 *table = NULL;
    guint n;
    guint m;
    guint prefix = 0;
    guint suffix = 0;
    guint rows;
    guint cols;
    guint i;
    guint j;
    guint k;

    if (g_strcmp0(before, after) == 0)
        return g_strdup("");

    a = split_lines(before, &n);
    b = split_lines(after, &m);
    out = g_string_new(NULL);
    g_string_append_printf(out, "--- %s\n+++ %s\n",
                           label_before != NULL ? label_before : "before",
                           label_after != NULL ? label_after : "after");

    /* The common head and tail need no table. */
    while (prefix < n && prefix < m && g_strcmp0(a[prefix], b[prefix]) == 0)
        prefix++;
    while (suffix < n - prefix && suffix < m - prefix &&
           g_strcmp0(a[n - 1 - suffix], b[m - 1 - suffix]) == 0)
        suffix++;

    rows = n - prefix - suffix;
    cols = m - prefix - suffix;

    if ((guint64)(rows + 1) * (guint64)(cols + 1) > DIFF_MAX_CELLS) {
        g_string_append_printf(out,
            "@@ too large to compare line by line: %u lines against %u "
            "@@\n", n, m);
        return g_string_free(g_steal_pointer(&out), FALSE);
    }

    /* table[i][j]: the longest common run of a[i..] and b[j..], middle only */
    table = g_new0(guint32, (gsize)(rows + 1) * (cols + 1));

    for (i = rows; i-- > 0;) {
        for (j = cols; j-- > 0;) {
            guint32 *cell = &table[(gsize)i * (cols + 1) + j];

            if (g_strcmp0(a[prefix + i], b[prefix + j]) == 0)
                *cell = table[(gsize)(i + 1) * (cols + 1) + j + 1] + 1;
            else
                *cell = MAX(table[(gsize)(i + 1) * (cols + 1) + j],
                            table[(gsize)i * (cols + 1) + j + 1]);
        }
    }

    /* The whole script: head, the middle walked through the table, tail. */
    ops = g_array_new(FALSE, FALSE, sizeof(DiffOp));

    for (k = 0; k < prefix; k++) {
        DiffOp op = { ' ', k, k };

        g_array_append_val(ops, op);
    }

    i = 0;
    j = 0;
    while (i < rows || j < cols) {
        DiffOp op;

        if (i < rows && j < cols &&
            g_strcmp0(a[prefix + i], b[prefix + j]) == 0) {
            op.op = ' ';
            op.a_line = prefix + i++;
            op.b_line = prefix + j++;
        } else if (i < rows &&
                   (j == cols ||
                    table[(gsize)(i + 1) * (cols + 1) + j] >=
                        table[(gsize)i * (cols + 1) + j + 1])) {
            /* a removal before its replacement, as diff(1) writes it */
            op.op = '-';
            op.a_line = prefix + i++;
            op.b_line = prefix + j;
        } else {
            op.op = '+';
            op.a_line = prefix + i;
            op.b_line = prefix + j++;
        }

        g_array_append_val(ops, op);
    }

    for (k = 0; k < suffix; k++) {
        DiffOp op = { ' ', n - suffix + k, m - suffix + k };

        g_array_append_val(ops, op);
    }

    /*
     * Hunks: each change with three lines of context either side, joined
     * when their context would touch.
     */
    k = 0;
    while (k < ops->len) {
        guint start;
        guint end;
        guint a_start;
        guint b_start;
        guint a_count = 0;
        guint b_count = 0;
        guint x;

        while (k < ops->len && g_array_index(ops, DiffOp, k).op == ' ')
            k++;
        if (k == ops->len)
            break;

        start = (k > DIFF_CONTEXT) ? k - DIFF_CONTEXT : 0;
        end = k;

        /* extend while another change is within twice the context */
        for (x = k; x < ops->len; x++) {
            if (g_array_index(ops, DiffOp, x).op != ' ')
                end = x;
            else if (x - end > 2 * DIFF_CONTEXT)
                break;
        }

        end = MIN(end + DIFF_CONTEXT, ops->len - 1);

        for (x = start; x <= end; x++) {
            gchar op = g_array_index(ops, DiffOp, x).op;

            if (op != '+')
                a_count++;
            if (op != '-')
                b_count++;
        }

        a_start = g_array_index(ops, DiffOp, start).a_line;
        b_start = g_array_index(ops, DiffOp, start).b_line;

        g_string_append_printf(out, "@@ -%u,%u +%u,%u @@\n",
                               a_count > 0 ? a_start + 1 : a_start, a_count,
                               b_count > 0 ? b_start + 1 : b_start, b_count);

        for (x = start; x <= end; x++) {
            DiffOp *op = &g_array_index(ops, DiffOp, x);

            g_string_append_printf(out, "%c%s\n", op->op,
                                   op->op == '+' ? b[op->b_line]
                                                 : a[op->a_line]);
        }

        k = end + 1;
    }

    return g_string_free(g_steal_pointer(&out), FALSE);
}

/* ── Skill test runs ─────────────────────────────────────────────── */

static gint64
db_newest_id(ClawtRevisions *self,
                          const gchar    *kind,
                          const gchar    *subject)
{
    g_return_val_if_fail(CLAWT_IS_REVISIONS(self), 0);

    return newest(self, kind, subject, NULL);
}

static gint64
db_start_test_run(ClawtRevisions *self,
                               const gchar    *skill,
                               const gchar    *test,
                               gint64          revision,
                               const gchar    *agent,
                               const gchar    *task_id)
{
    sqlite3_stmt *stmt = NULL;
    gint64 id = 0;

    g_return_val_if_fail(CLAWT_IS_REVISIONS(self), 0);

    if (sqlite3_prepare_v2(self->db,
            "INSERT INTO skill_test_runs (skill, test, revision, agent, "
            "  task_id, at, state) VALUES (?, ?, ?, ?, ?, ?, 'running')",
            -1, &stmt, NULL) != SQLITE_OK)
        return 0;

    sqlite3_bind_text(stmt, 1, skill, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, test, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, revision);
    sqlite3_bind_text(stmt, 4, agent, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, task_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 6, g_get_real_time() / G_USEC_PER_SEC);

    if (sqlite3_step(stmt) == SQLITE_DONE)
        id = sqlite3_last_insert_rowid(self->db);

    sqlite3_finalize(stmt);

    return id;
}

static gboolean
db_test_run_for_task(ClawtRevisions  *self,
                                  const gchar     *task_id,
                                  gchar          **out_skill,
                                  gchar          **out_test)
{
    sqlite3_stmt *stmt = NULL;
    gboolean found = FALSE;

    g_return_val_if_fail(CLAWT_IS_REVISIONS(self), FALSE);

    if (task_id == NULL ||
        sqlite3_prepare_v2(self->db,
            "SELECT skill, test FROM skill_test_runs WHERE task_id = ? AND "
            "state = 'running'", -1, &stmt, NULL) != SQLITE_OK)
        return FALSE;

    sqlite3_bind_text(stmt, 1, task_id, -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) == SQLITE_ROW) {
        found = TRUE;
        if (out_skill != NULL)
            *out_skill = g_strdup((const gchar *)sqlite3_column_text(stmt, 0));
        if (out_test != NULL)
            *out_test = g_strdup((const gchar *)sqlite3_column_text(stmt, 1));
    }

    sqlite3_finalize(stmt);

    return found;
}

static void
db_finish_test_run(ClawtRevisions *self,
                                const gchar    *task_id,
                                const gchar    *state,
                                const gchar    *detail)
{
    sqlite3_stmt *stmt = NULL;

    g_return_if_fail(CLAWT_IS_REVISIONS(self));

    if (sqlite3_prepare_v2(self->db,
            "UPDATE skill_test_runs SET state = ?, detail = ? "
            "WHERE task_id = ? AND state = 'running'", -1, &stmt,
            NULL) != SQLITE_OK)
        return;

    sqlite3_bind_text(stmt, 1, state, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, detail, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, task_id, -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

static JsonNode *
db_last_test_run(ClawtRevisions *self,
                              const gchar    *skill,
                              const gchar    *test)
{
    sqlite3_stmt *stmt = NULL;
    JsonNode *node = NULL;

    g_return_val_if_fail(CLAWT_IS_REVISIONS(self), NULL);

    if (sqlite3_prepare_v2(self->db,
            "SELECT at, state, detail, revision, agent, task_id "
            "FROM skill_test_runs WHERE skill = ? AND test = ? "
            "ORDER BY id DESC LIMIT 1", -1, &stmt, NULL) != SQLITE_OK)
        return NULL;

    sqlite3_bind_text(stmt, 1, skill, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, test, -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) == SQLITE_ROW) {
        g_autoptr(JsonBuilder) builder = json_builder_new();
        static const gchar *const text_columns[] = {
            NULL, "state", "detail", NULL, "agent", "task"
        };
        guint c;

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "at");
        json_builder_add_int_value(builder, sqlite3_column_int64(stmt, 0));
        json_builder_set_member_name(builder, "revision");
        json_builder_add_int_value(builder, sqlite3_column_int64(stmt, 3));

        for (c = 0; c < G_N_ELEMENTS(text_columns); c++) {
            if (text_columns[c] == NULL ||
                sqlite3_column_type(stmt, (gint)c) == SQLITE_NULL)
                continue;
            json_builder_set_member_name(builder, text_columns[c]);
            json_builder_add_string_value(builder,
                (const gchar *)sqlite3_column_text(stmt, (gint)c));
        }

        json_builder_end_object(builder);
        node = json_builder_get_root(builder);
    }

    sqlite3_finalize(stmt);

    return node;
}

/* ── The synchronous forms: under the lock ───────────────────────── */

gint64
clawt_revisions_record(ClawtRevisions  *self,
                       const gchar     *kind,
                       const gchar     *subject,
                       const gchar     *text,
                       const gchar     *author,
                       const gchar     *note,
                       GError         **error)
{
    gint64 id;

    g_return_val_if_fail(CLAWT_IS_REVISIONS(self), 0);

    g_mutex_lock(&self->lock);
    id = db_record(self, kind, subject, text, author, note, error);
    g_mutex_unlock(&self->lock);

    return id;
}

gboolean
clawt_revisions_is_kind(const gchar *kind)
{
    static const gchar *const kinds[] = { "config", "persona", "skill", NULL };

    return kind != NULL && g_strv_contains(kinds, kind);
}

JsonNode *
clawt_revisions_list(ClawtRevisions *self,
                     const gchar    *kind,
                     const gchar    *subject,
                     guint           limit)
{
    JsonNode *node;

    g_return_val_if_fail(CLAWT_IS_REVISIONS(self), NULL);

    g_mutex_lock(&self->lock);
    node = db_list(self, kind, subject, limit);
    g_mutex_unlock(&self->lock);

    return node;
}

gchar *
clawt_revisions_get(ClawtRevisions  *self,
                    gint64           id,
                    gchar          **out_kind,
                    gchar          **out_subject)
{
    gchar *text;

    g_return_val_if_fail(CLAWT_IS_REVISIONS(self), NULL);

    g_mutex_lock(&self->lock);
    text = db_get(self, id, out_kind, out_subject);
    g_mutex_unlock(&self->lock);

    return text;
}

guint
clawt_revisions_prune(ClawtRevisions *self, guint keep)
{
    guint removed;

    g_return_val_if_fail(CLAWT_IS_REVISIONS(self), 0);

    g_mutex_lock(&self->lock);
    removed = db_prune(self, keep);
    g_mutex_unlock(&self->lock);

    return removed;
}

gint64
clawt_revisions_newest_id(ClawtRevisions *self,
                          const gchar    *kind,
                          const gchar    *subject)
{
    gint64 id;

    g_return_val_if_fail(CLAWT_IS_REVISIONS(self), 0);

    g_mutex_lock(&self->lock);
    id = db_newest_id(self, kind, subject);
    g_mutex_unlock(&self->lock);

    return id;
}

gint64
clawt_revisions_start_test_run(ClawtRevisions *self,
                               const gchar    *skill,
                               const gchar    *test,
                               gint64          revision,
                               const gchar    *agent,
                               const gchar    *task_id)
{
    gint64 id;

    g_return_val_if_fail(CLAWT_IS_REVISIONS(self), 0);

    g_mutex_lock(&self->lock);
    id = db_start_test_run(self, skill, test, revision, agent, task_id);
    g_mutex_unlock(&self->lock);

    return id;
}

gboolean
clawt_revisions_test_run_for_task(ClawtRevisions  *self,
                                  const gchar     *task_id,
                                  gchar          **out_skill,
                                  gchar          **out_test)
{
    gboolean found;

    g_return_val_if_fail(CLAWT_IS_REVISIONS(self), FALSE);

    g_mutex_lock(&self->lock);
    found = db_test_run_for_task(self, task_id, out_skill, out_test);
    g_mutex_unlock(&self->lock);

    return found;
}

void
clawt_revisions_finish_test_run(ClawtRevisions *self,
                                const gchar    *task_id,
                                const gchar    *state,
                                const gchar    *detail)
{
    g_return_if_fail(CLAWT_IS_REVISIONS(self));

    g_mutex_lock(&self->lock);
    db_finish_test_run(self, task_id, state, detail);
    g_mutex_unlock(&self->lock);
}

JsonNode *
clawt_revisions_last_test_run(ClawtRevisions *self,
                              const gchar    *skill,
                              const gchar    *test)
{
    JsonNode *node;

    g_return_val_if_fail(CLAWT_IS_REVISIONS(self), NULL);

    g_mutex_lock(&self->lock);
    node = db_last_test_run(self, skill, test);
    g_mutex_unlock(&self->lock);

    return node;
}

/* ── The store's own thread (VENTURE #247) ───────────────────────── */

/* `<from>/FILE` is `<to>/FILE` from here on.  Under the lock. */
static void
db_rename_persona(ClawtRevisions *self, const gchar *from, const gchar *to)
{
    sqlite3_stmt *stmt = NULL;

    if (self->db == NULL)
        return;

    if (sqlite3_prepare_v2(self->db,
            "UPDATE revisions SET subject = ?2 || substr(subject,"
            " length(?1) + 1) WHERE kind = 'persona' AND"
            " substr(subject, 1, length(?1) + 1) = ?1 || '/'", -1, &stmt,
            NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, from, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, to, -1, SQLITE_TRANSIENT);
    }

    if (stmt == NULL || sqlite3_step(stmt) != SQLITE_DONE)
        g_warning("revisions: the history of %s's files was not carried to "
                  "%s: %s", from, to, sqlite3_errmsg(self->db));

    sqlite3_finalize(stmt);
}

typedef enum {
    JOB_RECORD,   /* a text, or a file read here, kept as a revision */
    JOB_PRUNE,
    JOB_RENAME,   /* @subject's persona files are @text's now */
    JOB_RUN,      /* a caller's function, answered through a GTask */
    JOB_MARK      /* nothing: clawt_revisions_flush() waits on it */
} JobKind;

typedef struct {
    JobKind              kind;

    /* JOB_RECORD */
    gchar               *what;
    gchar               *subject;
    gchar               *text;
    gchar               *root;      /* set for a file an agent can write */
    gchar               *path;
    gboolean             follow;
    gchar               *author;
    gchar               *note;
    guint64              version;   /* Asked.versions when it was asked */

    /* JOB_PRUNE */
    guint                keep;

    /* JOB_RUN */
    ClawtRevisionsJobFunc func;
    gpointer             data;
    GDestroyNotify       destroy;
    GTask               *task;
} Job;

static void
job_free(Job *job)
{
    g_free(job->what);
    g_free(job->subject);
    g_free(job->text);
    g_free(job->root);
    g_free(job->path);
    g_free(job->author);
    g_free(job->note);
    if (job->destroy != NULL)
        job->destroy(job->data);
    g_clear_object(&job->task);
    g_free(job);
}

/*
 * @job's place among its subject's versions.  One kept by path is read
 * when its turn comes, so what it holds is not known here and it is not
 * counted as another version; nor is a text the same as the one before,
 * which is kept as no new version at all.
 */
static void
count_version(ClawtRevisions *self, Job *job)
{
    g_autofree gchar *key = g_strconcat(job->what, " ", job->subject, NULL);
    Asked *asked;
    guint hash;

    g_mutex_lock(&self->idle_lock);

    asked = g_hash_table_lookup(self->asked, key);
    if (asked == NULL) {
        asked = g_new0(Asked, 1);
        g_hash_table_insert(self->asked, g_steal_pointer(&key), asked);
    }

    hash = job->text != NULL ? g_str_hash(job->text) : asked->last;
    if (hash != asked->last) {
        asked->versions++;
        asked->last = hash;
    }
    job->version = asked->versions;

    g_mutex_unlock(&self->idle_lock);
}

/* Whether as many later versions are waiting as are kept. */
static gboolean
is_superseded(ClawtRevisions *self, Job *job)
{
    g_autofree gchar *key = g_strconcat(job->what, " ", job->subject, NULL);
    Asked *asked;
    gboolean superseded;

    g_mutex_lock(&self->idle_lock);
    asked = g_hash_table_lookup(self->asked, key);
    superseded = self->keep > 0 && asked != NULL &&
                 asked->versions - job->version >= self->keep;
    g_mutex_unlock(&self->idle_lock);

    return superseded;
}

static void
queue_job(ClawtRevisions *self, Job *job)
{
    g_mutex_lock(&self->idle_lock);
    self->queued++;
    g_mutex_unlock(&self->idle_lock);

    g_thread_pool_push(self->worker, job, NULL);
}

static void
run_job(gpointer data, gpointer user_data)
{
    ClawtRevisions *self = user_data;
    Job *job = data;
    g_autoptr(GError) error = NULL;

    if (self->delay_ms > 0 && job->kind != JOB_MARK)
        g_usleep((gulong)self->delay_ms * 1000);

    switch (job->kind) {
    case JOB_RECORD:
        if (is_superseded(self, job))
            break;

        /* A file is read here, as it is now: missing means nothing to keep. */
        if (job->root != NULL) {
            if (!clawt_beneath_read(job->root, job->path, job->follow,
                                    CLAWT_BENEATH_TEXT_MAX, &job->text, NULL,
                                    NULL))
                break;
        } else if (job->path != NULL && job->text == NULL &&
                   !g_file_get_contents(job->path, &job->text, NULL, NULL)) {
            break;
        }

        g_mutex_lock(&self->lock);
        if (db_record(self, job->what, job->subject, job->text, job->author,
                      job->note, &error) == 0)
            g_warning("revisions: %s %s not kept: %s", job->what,
                      job->subject, error != NULL ? error->message : "?");
        g_mutex_unlock(&self->lock);
        break;

    case JOB_PRUNE:
        g_mutex_lock(&self->lock);
        db_prune(self, job->keep);
        g_mutex_unlock(&self->lock);
        break;

    case JOB_RENAME:
        g_mutex_lock(&self->lock);
        db_rename_persona(self, job->subject, job->text);
        g_mutex_unlock(&self->lock);
        break;

    case JOB_RUN: {
        JsonNode *node;

        /* Not under the lock: @func reads through the locked forms. */
        node = job->func(self, job->data, &error);

        if (node == NULL && error != NULL)
            g_task_return_error(job->task, g_steal_pointer(&error));
        else
            g_task_return_pointer(job->task, node,
                                  (GDestroyNotify)json_node_unref);
        break;
    }

    case JOB_MARK:
        break;
    }

    job_free(job);

    g_mutex_lock(&self->idle_lock);
    self->queued--;
    g_cond_broadcast(&self->idle_cond);
    g_mutex_unlock(&self->idle_lock);
}

void
clawt_revisions_record_later(ClawtRevisions *self,
                             const gchar    *kind,
                             const gchar    *subject,
                             const gchar    *text,
                             const gchar    *path,
                             const gchar    *author,
                             const gchar    *note)
{
    Job *job;

    g_return_if_fail(CLAWT_IS_REVISIONS(self));
    g_return_if_fail(kind != NULL && subject != NULL);
    g_return_if_fail(text != NULL || path != NULL);

    job = g_new0(Job, 1);
    job->kind = JOB_RECORD;
    job->what = g_strdup(kind);
    job->subject = g_strdup(subject);
    job->text = g_strdup(text);
    job->path = g_strdup(path);
    job->author = g_strdup(author);
    job->note = g_strdup(note);
    count_version(self, job);
    queue_job(self, job);
}

void
clawt_revisions_record_below_later(ClawtRevisions *self,
                                   const gchar    *kind,
                                   const gchar    *subject,
                                   const gchar    *root,
                                   const gchar    *path,
                                   gboolean        follow,
                                   const gchar    *author,
                                   const gchar    *note)
{
    Job *job;

    g_return_if_fail(CLAWT_IS_REVISIONS(self));
    g_return_if_fail(kind != NULL && subject != NULL);
    g_return_if_fail(root != NULL && path != NULL);

    job = g_new0(Job, 1);
    job->kind = JOB_RECORD;
    job->what = g_strdup(kind);
    job->subject = g_strdup(subject);
    job->root = g_strdup(root);
    job->path = g_strdup(path);
    job->follow = follow;
    job->author = g_strdup(author);
    job->note = g_strdup(note);
    queue_job(self, job);
}

void
clawt_revisions_prune_later(ClawtRevisions *self, guint keep)
{
    Job *job;

    g_return_if_fail(CLAWT_IS_REVISIONS(self));

    job = g_new0(Job, 1);
    job->kind = JOB_PRUNE;
    job->keep = keep;

    g_mutex_lock(&self->idle_lock);
    self->keep = keep;
    g_mutex_unlock(&self->idle_lock);

    queue_job(self, job);
}

void
clawt_revisions_rename_agent_later(ClawtRevisions *self,
                                   const gchar    *from,
                                   const gchar    *to)
{
    Job *job;

    g_return_if_fail(CLAWT_IS_REVISIONS(self));
    g_return_if_fail(from != NULL && to != NULL);

    job = g_new0(Job, 1);
    job->kind = JOB_RENAME;
    job->subject = g_strdup(from);
    job->text = g_strdup(to);
    queue_job(self, job);
}

void
clawt_revisions_run_async(ClawtRevisions        *self,
                          ClawtRevisionsJobFunc  func,
                          gpointer               data,
                          GDestroyNotify         destroy,
                          GCancellable          *cancellable,
                          GAsyncReadyCallback    callback,
                          gpointer               user_data)
{
    Job *job;

    g_return_if_fail(CLAWT_IS_REVISIONS(self));
    g_return_if_fail(func != NULL);

    job = g_new0(Job, 1);
    job->kind = JOB_RUN;
    job->func = func;
    job->data = data;
    job->destroy = destroy;

    /*
     * No source object: the worker drops its reference to the task, and
     * a task holding the store could make that the store's last.
     */
    job->task = g_task_new(NULL, cancellable, callback, user_data);
    g_task_set_source_tag(job->task, clawt_revisions_run_async);
    queue_job(self, job);
}

JsonNode *
clawt_revisions_run_finish(ClawtRevisions  *self,
                           GAsyncResult    *result,
                           GError         **error)
{
    (void)self;

    g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);

    return g_task_propagate_pointer(G_TASK(result), error);
}

void
clawt_revisions_flush(ClawtRevisions *self)
{
    g_return_if_fail(CLAWT_IS_REVISIONS(self));

    g_mutex_lock(&self->idle_lock);
    while (self->queued > 0)
        g_cond_wait(&self->idle_cond, &self->idle_lock);
    g_mutex_unlock(&self->idle_lock);
}

void
clawt_revisions_set_delay_for_testing(ClawtRevisions *self, guint ms)
{
    g_return_if_fail(CLAWT_IS_REVISIONS(self));

    self->delay_ms = ms;
}
