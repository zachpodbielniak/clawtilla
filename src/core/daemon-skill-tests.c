/*
 * daemon-skill-tests.c - Saved inputs a skill is checked against
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A skill changes -- edited by hand, taught, a proposal accepted -- and
 * nothing said whether it still does what it was for.  A skill may now
 * carry tests: `<skill>/tests/<name>.yaml`, each an input to hand an
 * agent that has the skill and what its answer must (`expect`) and must
 * not (`reject`) say:
 *
 *   input: "Summarise this changelog: ..."
 *   agent: scout            # optional; the run can name one instead
 *   expect: ["## Fixes"]    # each must appear, case-insensitively
 *   reject: ["TODO"]        # none may appear
 *
 * skill.test_run hands each input to a *scratch agent* (0.50.0): a
 * temporary copy of the named agent -- its runtime, model and computer,
 * but no name, team, roles, memory or other skills -- that has the skill
 * under test and nothing else, made for the run and removed when it
 * settles.  So a test checks the skill, not whatever the named agent
 * has learned or been given since.  The run is a task of its own, in a
 * room of its own (`skill-test:<skill>`), recorded against the skill's
 * current revision.  The scratch agent is never in the saved
 * configuration (clawt_config_add_scratch_agent()).  When the task settles its
 * result is checked and the run marked passed or failed, with why.
 * skill.tests lists a skill's tests with each one's last run.
 */

#include <yaml-glib.h>

#include "clawtilla.h"
#include "core/clawt-daemon-private.h"
#include "clawt-store-writer.h"

/* For g_ptr_array_sort(): the array holds gchar *, handed as gchar **. */
static gint
compare_names(
	gconstpointer a,
	gconstpointer b
){
	return g_strcmp0(*(const gchar * const *)a, *(const gchar * const *)b);
}

typedef struct {
	gchar  *name;
	gchar  *input;
	gchar  *agent;
	gchar **expect;
	gchar **reject;
} SkillTest;

static void
skill_test_free(
	SkillTest *test
){
	g_free(test->name);
	g_free(test->input);
	g_free(test->agent);
	g_strfreev(test->expect);
	g_strfreev(test->reject);
	g_free(test);
}

/* A sequence of strings, or a single string, as a NULL-terminated list. */
static gchar **
strings_of(
	YamlMapping *mapping,
	const gchar *key
){
	YamlNode *node = yaml_mapping_get_member(mapping, key);
	g_autoptr(GStrvBuilder) out = g_strv_builder_new();

	if (node == NULL)
		return NULL;

	if (yaml_node_get_node_type(node) == YAML_NODE_SCALAR) {
		g_strv_builder_add(out, yaml_node_get_string(node));
	} else if (yaml_node_get_node_type(node) == YAML_NODE_SEQUENCE) {
		YamlSequence *sequence = yaml_node_get_sequence(node);
		guint i;

		for (i = 0; i < yaml_sequence_get_length(sequence); i++) {
			YamlNode *item = yaml_sequence_get_element(sequence, i);

			if (yaml_node_get_node_type(item) == YAML_NODE_SCALAR)
				g_strv_builder_add(out, yaml_node_get_string(item));
		}
	}

	return g_strv_builder_end(out);
}

/*
 * The tests of a skill, sorted by name.  A file that does not parse, or
 * has no input, is reported in @problems rather than silently skipped.
 */
static GPtrArray *
load_tests(
	ClawtSkill *skill,
	GPtrArray  *problems
){
	GPtrArray *tests = g_ptr_array_new_with_free_func(
		(GDestroyNotify)skill_test_free);
	g_autofree gchar *dir = NULL;
	g_autoptr(GDir) listing = NULL;
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
	const gchar *entry;
	guint i;

	if (clawt_skill_get_directory(skill) == NULL)
		return tests;

	dir = g_build_filename(clawt_skill_get_directory(skill), "tests", NULL);
	listing = g_dir_open(dir, 0, NULL);

	if (listing == NULL)
		return tests;

	while ((entry = g_dir_read_name(listing)) != NULL) {
		if (g_str_has_suffix(entry, ".yaml") || g_str_has_suffix(entry,
		                                                         ".yml"))
			g_ptr_array_add(names, g_strdup(entry));
	}

	g_ptr_array_sort(names, compare_names);

	for (i = 0; i < names->len; i++) {
		const gchar *file_name = g_ptr_array_index(names, i);
		g_autofree gchar *path = g_build_filename(dir, file_name, NULL);
		g_autofree gchar *text = NULL;
		g_autoptr(YamlParser) parser = yaml_parser_new();
		g_autoptr(GError) error = NULL;
		YamlNode *root;
		YamlMapping *mapping;
		SkillTest *test;
		const gchar *input;

		if (!g_file_get_contents(path, &text, NULL, &error) ||
		    !yaml_parser_load_from_data(parser, text, -1, &error)) {
			g_ptr_array_add(problems, g_strdup_printf("%s: %s", file_name,
			                                          error->message));
			continue;
		}

		root = yaml_parser_get_root(parser);

		if (root == NULL || yaml_node_get_node_type(root) !=
		                    YAML_NODE_MAPPING) {
			g_ptr_array_add(problems, g_strdup_printf(
				"%s: not a mapping of input, expect and reject",
				file_name));
			continue;
		}

		mapping = yaml_node_get_mapping(root);
		input = yaml_mapping_get_string_member(mapping, "input");

		if (input == NULL || *input == '\0') {
			g_ptr_array_add(problems, g_strdup_printf("%s: has no input",
			                                          file_name));
			continue;
		}

		test = g_new0(SkillTest, 1);
		test->name = g_strndup(file_name, strrchr(file_name, '.') -
		                                  file_name);
		test->input = g_strdup(input);
		test->agent = g_strdup(yaml_mapping_get_string_member(mapping,
		                                                      "agent"));
		test->expect = strings_of(mapping, "expect");
		test->reject = strings_of(mapping, "reject");
		g_ptr_array_add(tests, test);
	}

	return tests;
}

/* Whether @needle is in @haystack, ignoring case. */
static gboolean
says(
	const gchar *haystack,
	const gchar *needle
){
	g_autofree gchar *a = g_utf8_casefold(haystack != NULL ? haystack : "",
	                                      -1);
	g_autofree gchar *b = g_utf8_casefold(needle, -1);

	return strstr(a, b) != NULL;
}

/*
 * A test's verdict on a result: every `expect` said, no `reject` said.
 * Returns the reason it failed, or NULL when it passed.
 */
gchar *
clawt_daemon_skill_test_verdict(
	const gchar         *result,
	const gchar * const *expect,
	const gchar * const *reject
){
	guint i;

	for (i = 0; expect != NULL && expect[i] != NULL; i++) {
		if (!says(result, expect[i]))
			return g_strdup_printf("the answer does not say \"%s\"",
			                       expect[i]);
	}

	for (i = 0; reject != NULL && reject[i] != NULL; i++) {
		if (says(result, reject[i]))
			return g_strdup_printf("the answer says \"%s\", which it must "
			                       "not", reject[i]);
	}

	return NULL;
}

/* ── Scratch agents (0.50.0) ─────────────────────────────────────── */

#define SCRATCH_PREFIX "skilltest-"

/* A run's scratch agent and the room it ran in. */
typedef struct {
	gchar *agent_id;
	gchar *room_id;
} Scratch;

static void
scratch_free(
	Scratch *scratch
){
	g_free(scratch->agent_id);
	g_free(scratch->room_id);
	g_free(scratch);
}

/* Where scratch agents work: under the daemon's state, never a user's. */
static gchar *
scratch_root(ClawtDaemon *self)
{
	return g_build_filename(self->state_dir, "scratch", NULL);
}

/*
 * A scratch agent and everything it left: stopped, its workspace and
 * state directory removed, and out of the configuration.
 */
static void
scratch_remove(
	ClawtDaemon *self,
	const gchar *agent_id
){
	g_autofree gchar *root = scratch_root(self);
	g_autofree gchar *workspace = g_build_filename(root, agent_id, NULL);
	g_autofree gchar *agents_root = g_build_filename(self->state_dir,
	                                                 "agents", NULL);
	g_autofree gchar *state = g_build_filename(agents_root, agent_id, NULL);

	/*
	 * Drop renders before the stop, and remove the trees only after
	 * load() has queued the mailbox close.  One job, so a render cannot
	 * recreate the workspace between the two removes (VENTURE #465).
	 * This runs from an idle on the loop: it must not wait.
	 */
	clawt_daemon_render_skip_agent(self, agent_id);

	/*
	 * Its machine too: the container is the copy's own and is made for
	 * this run, so left up it ran on under an agent nobody can name.  A
	 * shared one stops only when nobody else is on it.
	 */
	if (clawt_agent_manager_get(self->agents, agent_id) != NULL)
		clawt_daemon_stop_agent_for_good(self, agent_id, TRUE,
		                                 "the skill test's scratch agent "
		                                 "was removed");

	if (self->config != NULL &&
	    clawt_config_remove_scratch_agent(self->config, agent_id)) {
		/* agent.removed: on_agent_removed_announce() */
		clawt_agent_manager_load(self->agents, NULL);
	} else if (self->agents != NULL &&
	           clawt_agent_manager_get(self->agents, agent_id) != NULL &&
	           (self->config == NULL ||
	            clawt_config_get_agent(self->config, agent_id) == NULL)) {
		clawt_agent_manager_load(self->agents, NULL);
	}

	{
		g_autofree gchar *what_workspace = g_strdup_printf(
			"skill test: scratch agent %s's workspace", agent_id);
		g_autofree gchar *what_state = g_strdup_printf(
			"skill test: scratch agent %s's state", agent_id);

		clawt_daemon_purge_two_dirs(self, agent_id, workspace, root,
		                            what_workspace, state, agents_root,
		                            what_state);
	}
}

/*
 * A scratch agent for a run of @skill, copied from @from_id and
 * started.  Refused for a VM: a machine built and torn down per test is
 * not a test of a skill.
 */
/* A scratch agent's start: one that did not happen removes it. */
static void
on_scratch_started(
	ClawtDaemon  *self,
	const gchar  *agent_id,
	const GError *error,
	gpointer      data
){
	(void)data;

	if (error == NULL)
		return;

	/*
	 * The task can settle before this start finishes (VENTURE #358).
	 * The removal drops the agent, and this start is refused: nothing
	 * is launched and nothing is written back.  The error is the
	 * refusal.  Logged at info, not warning: a warning here is the
	 * removal winning, which is the designed outcome (VENTURE #465).
	 * A start that failed while the agent is still in the fleet is
	 * still a warning below.
	 */
	if (agent_id == NULL ||
	    clawt_daemon_render_is_purging(self, agent_id) ||
	    self->config == NULL ||
	    clawt_config_get_agent(self->config, agent_id) == NULL) {
		g_info("skill test: scratch agent %s was not started: %s",
		       agent_id != NULL ? agent_id : "?",
		       error->message != NULL ? error->message : "not started");
		return;
	}

	g_warning("skill test: scratch agent %s did not start: %s", agent_id,
	          error->message);
	scratch_remove(self, agent_id);
}

static gchar *
scratch_make(
	ClawtDaemon  *self,
	const gchar  *from_id,
	const gchar  *skill,
	GError      **error
){
	ClawtAgentConfig *from = clawt_config_get_agent(self->config, from_id);
	g_autofree gchar *root = scratch_root(self);
	g_autofree gchar *id = NULL;
	g_autofree gchar *workspace = NULL;
	const gchar *computer;

	if (from == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "no agent '%s' to run the test as", from_id);
		return NULL;
	}

	computer = clawt_agent_config_get_string(from, "computer.type");
	if (g_strcmp0(computer, "vm") == 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "'%s' works in a VM, and a test's scratch agent would "
		            "build a machine of its own; name an agent on the host "
		            "or in a container", from_id);
		return NULL;
	}

	id = g_strdup_printf(SCRATCH_PREFIX "%08x", g_random_int());
	workspace = g_build_filename(root, id, NULL);
	if (!clawt_ensure_dir(workspace, 0700, error))
		return NULL;

	if (clawt_config_add_scratch_agent(self->config, id, from_id, skill,
	                                   workspace, error) == NULL)
		return NULL;

	clawt_agent_manager_load(self->agents, NULL);
	clawt_event_bus_emit(self->bus, "agent.created", id);

	/*
	 * Without holding the loop (VENTURE #358): the scratch agent's files
	 * go to the render worker and its computer comes up on a thread.  A
	 * start that fails removes it then, and says why.
	 */
	clawt_daemon_start_agent_then(self, id, on_scratch_started, NULL, NULL);

	return g_steal_pointer(&id);
}

void
clawt_daemon_skill_tests_readd(
	ClawtDaemon *self,
	ClawtConfig *previous
){
	GPtrArray *agents;
	guint i;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (previous == NULL || self->config == NULL)
		return;

	/* Each scratch agent the old configuration had, copied over as is. */
	agents = clawt_config_get_agents(previous);
	for (i = 0; agents != NULL && i < agents->len; i++) {
		ClawtAgentConfig *agent = g_ptr_array_index(agents, i);
		const gchar *workspace;
		g_auto(GStrv) skills = NULL;
		const gchar *from;
		g_autoptr(GError) error = NULL;

		if (!clawt_agent_config_is_scratch(agent))
			continue;

		workspace = clawt_agent_config_get_string(agent, "workspace");
		skills = clawt_agent_config_get_string_list(agent, "skills");
		from = clawt_agent_config_get_string(agent, "scratch_from");

		if (from == NULL || skills == NULL || skills[0] == NULL ||
		    clawt_config_add_scratch_agent(self->config,
		        clawt_agent_config_get_id(agent), from, skills[0],
		        workspace, &error) == NULL)
			g_message("skill test: scratch agent %s did not survive the "
			          "reload: %s", clawt_agent_config_get_id(agent),
			          error != NULL ? error->message
			                        : "the agent it copied is gone");
	}
}

void
clawt_daemon_skill_tests_teardown(ClawtDaemon *self)
{
	g_autoptr(GList) ids = NULL;
	GList *l;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->scratch_agents == NULL)
		return;

	ids = g_hash_table_get_values(self->scratch_agents);
	for (l = ids; l != NULL; l = l->next)
		scratch_remove(self, ((Scratch *)l->data)->agent_id);

	g_clear_pointer(&self->scratch_agents, g_hash_table_unref);
}

void
clawt_daemon_skill_tests_sweep(ClawtDaemon *self)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *agents_root = NULL;
	g_autoptr(GDir) dir = NULL;
	const gchar *entry;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->state_dir == NULL)
		return;

	/*
	 * Left by a daemon that stopped mid-test: its scratch agents were
	 * never saved, so only their directories remain, and only the
	 * ones named as scratch agents are touched.
	 */
	root = scratch_root(self);
	agents_root = g_build_filename(self->state_dir, "agents", NULL);
	dir = g_dir_open(root, 0, NULL);

	while (dir != NULL && (entry = g_dir_read_name(dir)) != NULL) {
		g_autofree gchar *workspace = NULL;
		g_autofree gchar *state = NULL;

		/* a scratch agent of this daemon's own, still running a test */
		if (!g_str_has_prefix(entry, SCRATCH_PREFIX) ||
		    (self->config != NULL &&
		     clawt_config_get_agent(self->config, entry) != NULL))
			continue;

		workspace = g_build_filename(root, entry, NULL);
		state = g_build_filename(agents_root, entry, NULL);

		/* As one that ended is removed: its store too, and what it
		 * spent is kept. */
		clawt_daemon_purge_two_dirs(self, entry, workspace, root,
		                            "a skill test's workspace", state,
		                            agents_root, "a skill test's state");
	}
}

/* The removal itself, off the task-changed emission it was asked from. */
typedef struct {
	ClawtDaemon *daemon;
	Scratch     *scratch;
} ScratchRelease;

/*
 * Frees the release once, as the source's destroy notify.  The idle
 * must not free it too: a callback that returns G_SOURCE_REMOVE is
 * followed by that notify, and both freeing is a double-free.  The
 * notify also runs when the context goes away before the idle does.
 */
static void
scratch_release_free(
	gpointer data
){
	ScratchRelease *release = data;

	g_object_unref(release->daemon);
	scratch_free(release->scratch);
	g_free(release);
}

static gboolean
scratch_release_idle(
	gpointer data
){
	ScratchRelease *release = data;

	scratch_remove(release->daemon, release->scratch->agent_id);
	if (release->scratch->room_id != NULL)
		clawt_room_manager_remove(release->daemon->rooms,
		                          release->scratch->room_id);

	return G_SOURCE_REMOVE;
}

/*
 * The run of @task_id settled: its scratch agent goes once that signal
 * has returned.  DEFAULT_IDLE, and always a source.  Invoke from the
 * signal runs the removal inline, because the thread iterating the
 * context owns it, and the idle priority is ignored (VENTURE #1153).
 */
static void
scratch_release(
	ClawtDaemon *self,
	const gchar *task_id
){
	ScratchRelease *release;
	gpointer key = NULL;
	gpointer value = NULL;

	if (self->scratch_agents == NULL ||
	    !g_hash_table_steal_extended(self->scratch_agents, task_id, &key,
	                                 &value))
		return;

	g_free(key);
	release = g_new0(ScratchRelease, 1);
	release->daemon = g_object_ref(self);
	release->scratch = value;
	clawt_store_writer_return_at(self->main_context, G_PRIORITY_DEFAULT_IDLE,
	                             scratch_release_idle, release,
	                             scratch_release_free);
}

/* ── The runs' records, on the history's thread (VENTURE #253) ──── */

/* A finish to record: the job's data. */
typedef struct {
	gchar *task_id;
	gchar *state;
	gchar *detail;
} TestRunMark;

static void
test_run_mark_free(gpointer data)
{
	TestRunMark *mark = data;

	g_free(mark->task_id);
	g_free(mark->state);
	g_free(mark->detail);
	g_free(mark);
}

static JsonNode *
finish_test_run_job(
	ClawtRevisions  *revisions,
	gpointer         data,
	GError         **error
){
	TestRunMark *mark = data;

	(void)error;
	clawt_revisions_finish_test_run(revisions, mark->task_id, mark->state,
	                                mark->detail);
	return json_node_new(JSON_NODE_NULL);
}

/* Marks the run of @task_id @state, after every record queued before. */
static void
finish_later(
	ClawtDaemon *self,
	const gchar *task_id,
	const gchar *state,
	const gchar *detail
){
	TestRunMark *mark = g_new0(TestRunMark, 1);

	mark->task_id = g_strdup(task_id);
	mark->state = g_strdup(state);
	mark->detail = g_strdup(detail);
	clawt_revisions_run_async(self->revisions, finish_test_run_job, mark,
	                          test_run_mark_free, NULL, NULL, NULL);
}

/* Which test @data (a task id) is a run of: {skill, test}, or {}. */
static JsonNode *
find_test_run_job(
	ClawtRevisions  *revisions,
	gpointer         data,
	GError         **error
){
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autofree gchar *skill = NULL;
	g_autofree gchar *test = NULL;

	(void)error;
	json_builder_begin_object(builder);

	if (clawt_revisions_test_run_for_task(revisions, data, &skill, &test)) {
		json_builder_set_member_name(builder, "skill");
		json_builder_add_string_value(builder, skill);
		json_builder_set_member_name(builder, "test");
		json_builder_add_string_value(builder, test);
	}

	json_builder_end_object(builder);
	return json_builder_get_root(builder);
}

/* A run that ended, waiting to learn which test it was. */
typedef struct {
	ClawtDaemon *daemon;  /* owned */
	ClawtTask   *task;    /* owned */
} SettledRun;

/*
 * The test this task ran, found on the history's thread: checked here
 * against the test as it reads now, and the verdict recorded there.
 */
static void
on_test_run_found(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	SettledRun *run = user_data;
	ClawtDaemon *self = run->daemon;
	ClawtTask *task = run->task;
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GPtrArray) problems = NULL;
	g_autoptr(GPtrArray) tests = NULL;
	const gchar *skill_name;
	const gchar *test_name;
	ClawtSkill *skill;
	guint i;

	(void)source;

	if (self->revisions == NULL)
		goto done;

	node = clawt_revisions_run_finish(self->revisions, result, NULL);
	skill_name = (node != NULL)
		? json_object_get_string_member_with_default(
			json_node_get_object(node), "skill", NULL)
		: NULL;
	test_name = (node != NULL)
		? json_object_get_string_member_with_default(
			json_node_get_object(node), "test", NULL)
		: NULL;

	/* Not a run that is still open: nothing to mark. */
	if (skill_name == NULL || test_name == NULL)
		goto done;

	if (clawt_task_get_state(task) != CLAWT_TASK_COMPLETED) {
		g_autofree gchar *why = g_strdup_printf(
			"the run ended %s: %s",
			clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE,
			                   clawt_task_get_state(task)),
			clawt_task_get_reason(task) != NULL
				? clawt_task_get_reason(task) : "no reason given");

		finish_later(self, clawt_task_get_id(task), "error", why);
		goto done;
	}

	/* The test as it reads now: its expectations, against the answer. */
	skill = (self->skills != NULL)
		? clawt_skill_library_lookup(self->skills, skill_name) : NULL;
	problems = g_ptr_array_new_with_free_func(g_free);
	tests = (skill != NULL) ? load_tests(skill, problems) : NULL;

	for (i = 0; tests != NULL && i < tests->len; i++) {
		SkillTest *test = g_ptr_array_index(tests, i);
		g_autofree gchar *failed = NULL;

		if (g_strcmp0(test->name, test_name) != 0)
			continue;

		failed = clawt_daemon_skill_test_verdict(
			clawt_task_get_result(task),
			(const gchar * const *)test->expect,
			(const gchar * const *)test->reject);
		finish_later(self, clawt_task_get_id(task),
		             failed == NULL ? "passed" : "failed",
		             failed != NULL ? failed : "every expectation was met");
		goto done;
	}

	finish_later(self, clawt_task_get_id(task), "error",
	             "the test was removed while it ran");

done:
	g_boxed_free(CLAWT_TYPE_TASK, run->task);
	g_object_unref(run->daemon);
	g_free(run);
}

/*
 * A task that ended: if it is a skill test's, check it and record why.
 * Only a task the tests started (origin `skill-test`) is looked up, and
 * on the history's thread (VENTURE #253): every task that ends passes
 * here, and the lookup was a query on the main loop for each of them.
 */
void
clawt_daemon_skill_tests_settled(
	ClawtDaemon *self,
	ClawtTask   *task
){
	SettledRun *run;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (task != NULL)
		scratch_release(self, clawt_task_get_id(task));

	if (self->revisions == NULL || task == NULL ||
	    g_strcmp0(clawt_task_get_origin(task), "skill-test") != 0)
		return;

	run = g_new0(SettledRun, 1);
	run->daemon = g_object_ref(self);
	run->task = g_boxed_copy(CLAWT_TYPE_TASK, task);
	clawt_revisions_run_async(self->revisions, find_test_run_job,
	                          g_strdup(clawt_task_get_id(task)), g_free, NULL,
	                          on_test_run_found, run);
}

/* A run to record as started: the job's data. */
typedef struct {
	gchar *skill;
	gchar *test;
	gchar *agent;
	gchar *task_id;
} TestRunStart;

static void
test_run_start_free(gpointer data)
{
	TestRunStart *begin = data;

	g_free(begin->skill);
	g_free(begin->test);
	g_free(begin->agent);
	g_free(begin->task_id);
	g_free(begin);
}

static JsonNode *
start_test_run_job(
	ClawtRevisions  *revisions,
	gpointer         data,
	GError         **error
){
	TestRunStart *begin = data;
	gint64 revision;

	(void)error;
	revision = clawt_revisions_newest_id(revisions, "skill", begin->skill);
	clawt_revisions_start_test_run(revisions, begin->skill, begin->test,
	                               revision, begin->agent, begin->task_id);
	return json_node_new(JSON_NODE_NULL);
}

/* Hands one test's input to @agent_id, as a task in the test room. */
static gchar *
run_one(
	ClawtDaemon  *self,
	ClawtSkill   *skill,
	SkillTest    *test,
	const gchar  *agent_id,
	const gchar  *as,
	gchar       **room_id,
	GError      **error
){
	const gchar *name = clawt_skill_get_name(skill);
	ClawtRoom *room;
	ClawtTask *task;
	g_autofree gchar *body = NULL;

	room = clawt_room_manager_get_skill_test(self->rooms, name, agent_id);
	if (room_id != NULL)
		*room_id = g_strdup(clawt_room_get_id(room));
	task = clawt_task_manager_create(self->tasks, "skill-test", agent_id,
	                                 test->input, NULL, error);

	if (task == NULL)
		return NULL;

	{
		g_autofree gchar *title = g_strdup_printf("Test %s of skill %s",
		                                          test->name, name);

		clawt_task_set_title(task, title);
		clawt_task_manager_save(self->tasks, task, NULL);
	}

	/*
	 * Recorded on the history's thread (VENTURE #253), against the
	 * skill's newest revision there, before anything the run's end can
	 * queue: the store runs its jobs in order.
	 */
	{
		TestRunStart *begin = g_new0(TestRunStart, 1);

		begin->skill = g_strdup(name);
		begin->test = g_strdup(test->name);
		begin->agent = g_strdup(as != NULL ? as : agent_id);
		begin->task_id = g_strdup(clawt_task_get_id(task));
		clawt_revisions_run_async(self->revisions, start_test_run_job, begin,
		                          test_run_start_free, NULL, NULL, NULL);
	}
	clawt_task_manager_start(self->tasks, clawt_task_get_id(task));

	/*
	 * Said to the agent: what this is, so it answers rather than asks.
	 * The skill is named, since using it is the point of the test.
	 */
	body = g_strdup_printf(
		"%s\n\n[clawtilla] This is test %s of your skill %s. Use the skill, "
		"answer as you would for real, and finish your turn: your final "
		"message is what is checked.", test->input, test->name, name);

	if (clawt_mailbox_router_send_brief(self->router, "skill-test",
	                                    clawt_room_get_id(room), body, task,
	                                    error) < 0) {
		clawt_task_manager_fail(self->tasks, clawt_task_get_id(task),
		                        (error != NULL && *error != NULL)
		                            ? (*error)->message
		                            : "it could not be delivered");
		return NULL;
	}

	return g_strdup(clawt_task_get_id(task));
}

/* Whether @agent_id has @skill in effect, by the one resolver. */
static gboolean
agent_has_skill(
	ClawtDaemon *self,
	const gchar *agent_id,
	const gchar *skill
){
	ClawtAgentConfig *config = clawt_config_get_agent(self->config, agent_id);
	g_autoptr(GPtrArray) bindings = NULL;
	guint i;

	if (config == NULL)
		return FALSE;

	bindings = clawt_skill_resolve_for_agent(self->config, config,
	                                         self->skills);

	for (i = 0; bindings != NULL && i < bindings->len; i++) {
		ClawtSkillBinding *binding = g_ptr_array_index(bindings, i);

		if (g_strcmp0(clawt_skill_binding_get_name(binding), skill) == 0 &&
		    clawt_skill_binding_is_active(binding))
			return TRUE;
	}

	return FALSE;
}

/* skill.tests: whose last runs to read (VENTURE #253). */
typedef struct {
	gchar     *skill;
	GPtrArray *names;  /* gchar *: the tests */
} LastRuns;

static void
last_runs_free(gpointer data)
{
	LastRuns *last = data;

	g_free(last->skill);
	g_ptr_array_unref(last->names);
	g_free(last);
}

/* On the history's thread: {test name: its last run} for each that ran. */
static JsonNode *
last_runs_job(
	ClawtRevisions  *revisions,
	gpointer         data,
	GError         **error
){
	LastRuns *last = data;
	g_autoptr(JsonBuilder) builder = json_builder_new();
	guint i;

	(void)error;
	json_builder_begin_object(builder);

	for (i = 0; i < last->names->len; i++) {
		const gchar *test = g_ptr_array_index(last->names, i);
		JsonNode *run = clawt_revisions_last_test_run(revisions, last->skill,
		                                              test);

		if (run == NULL)
			continue;

		json_builder_set_member_name(builder, test);
		json_builder_add_value(builder, run);
	}

	json_builder_end_object(builder);
	return json_builder_get_root(builder);
}

/* skill.tests' answer: the tests, each with its last run from @runs. */
static JsonNode *
tests_reply(
	JsonNode   *request,
	GPtrArray  *tests,
	GPtrArray  *problems,
	JsonObject *runs
){
	g_autoptr(JsonBuilder) builder = json_builder_new();
	guint i;

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "tests");
	json_builder_begin_array(builder);

	for (i = 0; i < tests->len; i++) {
		SkillTest *test = g_ptr_array_index(tests, i);

		json_builder_begin_object(builder);
		clawt_daemon_add_string_member(builder, "name", test->name);
		clawt_daemon_add_string_member(builder, "input", test->input);
		clawt_daemon_add_string_member(builder, "agent", test->agent);
		if (runs != NULL && json_object_has_member(runs, test->name)) {
			json_builder_set_member_name(builder, "last");
			json_builder_add_value(builder, json_node_copy(
				json_object_get_member(runs, test->name)));
		}
		json_builder_end_object(builder);
	}

	json_builder_end_array(builder);
	json_builder_set_member_name(builder, "problems");
	json_builder_begin_array(builder);
	for (i = 0; i < problems->len; i++)
		json_builder_add_string_value(builder, g_ptr_array_index(problems, i));
	json_builder_end_array(builder);
	json_builder_end_object(builder);

	return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

/* skill.tests, deferred until the last runs have been read. */
typedef struct {
	ClawtDaemon     *daemon;   /* owned */
	ClawtIpcPending *pending;
	GPtrArray       *tests;    /* SkillTest *, owned */
	GPtrArray       *problems; /* gchar *, owned */
} TestsReply;

static void
on_last_runs(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	TestsReply *answer = user_data;
	JsonNode *request = clawt_ipc_pending_get_request(answer->pending);
	g_autoptr(JsonNode) runs = NULL;
	g_autoptr(GError) error = NULL;

	(void)source;

	if (answer->daemon->revisions != NULL)
		runs = clawt_revisions_run_finish(answer->daemon->revisions, result,
		                                  &error);

	if (runs == NULL)
		clawt_ipc_pending_respond(answer->pending,
			clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
			                    error != NULL ? error->message
			                                  : "the history has closed"));
	else
		clawt_ipc_pending_respond(answer->pending,
			tests_reply(request, answer->tests, answer->problems,
			            json_node_get_object(runs)));

	g_object_unref(answer->daemon);
	g_ptr_array_unref(answer->tests);
	g_ptr_array_unref(answer->problems);
	g_free(answer);
}

JsonNode *
clawt_daemon_handle_skill_tests(
	ClawtDaemon  *self,
	const gchar  *kind,
	JsonNode     *request,
	JsonObject   *payload,
	gboolean     *handled
){
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(GPtrArray) problems = NULL;
	g_autoptr(GPtrArray) tests = NULL;
	const gchar *name;
	ClawtSkill *skill;
	guint i;

	if (g_strcmp0(kind, "skill.tests") != 0 &&
	    g_strcmp0(kind, "skill.test_run") != 0) {
		*handled = FALSE;
		return NULL;
	}

	*handled = TRUE;
	name = clawt_ipc_payload_string(payload, "skill");
	skill = (self->skills != NULL && name != NULL)
		? clawt_skill_library_lookup(self->skills, name) : NULL;

	if (skill == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
		                           "no such skill");

	if (self->revisions == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
		                           "test runs are kept in revisions.db, "
		                           "which could not be opened");

	problems = g_ptr_array_new_with_free_func(g_free);
	tests = load_tests(skill, problems);
	builder = json_builder_new();

	if (g_strcmp0(kind, "skill.tests") == 0) {
		LastRuns *last = g_new0(LastRuns, 1);
		ClawtIpcPending *pending = NULL;
		JsonNode *runs;
		JsonNode *reply;

		last->skill = g_strdup(name);
		last->names = g_ptr_array_new_with_free_func(g_free);
		for (i = 0; i < tests->len; i++)
			g_ptr_array_add(last->names, g_strdup(
				((SkillTest *)g_ptr_array_index(tests, i))->name));

		/*
		 * Each test's last run, read on the history's thread after every
		 * record queued before (VENTURE #253) and answered with a
		 * deferred reply; in-process, with nobody to answer later, the
		 * queue is waited for and the same read done here.
		 */
		if (self->ipc_server != NULL &&
		    clawt_ipc_server_can_defer(self->ipc_server))
			pending = clawt_ipc_server_defer(self->ipc_server, request);

		if (pending != NULL) {
			TestsReply *answer = g_new0(TestsReply, 1);

			answer->daemon = g_object_ref(self);
			answer->pending = pending;
			answer->tests = g_steal_pointer(&tests);
			answer->problems = g_steal_pointer(&problems);
			clawt_revisions_run_async(self->revisions, last_runs_job, last,
			                          last_runs_free, NULL, on_last_runs,
			                          answer);
			return NULL;
		}

		clawt_revisions_flush(self->revisions);
		runs = last_runs_job(self->revisions, last, NULL);
		last_runs_free(last);
		reply = tests_reply(request, tests, problems,
		                    json_node_get_object(runs));
		json_node_unref(runs);
		return reply;
	}

	/* skill.test_run: one named test, or every one. */
	{
		const gchar *only = clawt_ipc_payload_string(payload, "test");
		const gchar *agent = clawt_ipc_payload_string(payload, "agent");
		guint started = 0;

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "runs");
		json_builder_begin_array(builder);

		for (i = 0; i < tests->len; i++) {
			SkillTest *test = g_ptr_array_index(tests, i);
			const gchar *who = (agent != NULL) ? agent : test->agent;
			g_autoptr(GError) error = NULL;
			g_autofree gchar *task_id = NULL;
			g_autofree gchar *scratch_id = NULL;
			g_autofree gchar *room_id = NULL;

			if (only != NULL && g_strcmp0(only, test->name) != 0)
				continue;

			if (who == NULL)
				return clawt_ipc_error_new(request,
				    CLAWT_ERROR_INVALID_ARGUMENT,
				    "name the agent to run it (`agent`), or put one in the "
				    "test file");

			/*
			 * A scratch copy of the agent named, with this skill
			 * alone (0.50.0): the run checks the skill, not what
			 * the agent has learned or been given since.
			 */
			scratch_id = scratch_make(self, who, name, &error);
			if (scratch_id == NULL)
				return clawt_ipc_error_new(request, error->code,
				                           error->message);

			if (!agent_has_skill(self, scratch_id, name)) {
				scratch_remove(self, scratch_id);
				return clawt_ipc_error_new(request,
				    CLAWT_ERROR_INVALID_ARGUMENT,
				    "this skill is not in effect even for an agent given "
				    "it alone (is it switched off in the library?), so "
				    "the test would test nothing");
			}

			task_id = run_one(self, skill, test, scratch_id, who,
			                  &room_id, &error);

			if (task_id == NULL) {
				scratch_remove(self, scratch_id);
				return clawt_ipc_error_new(request, error->code,
				                           error->message);
			}

			{
				Scratch *scratch = g_new0(Scratch, 1);

				scratch->agent_id = g_strdup(scratch_id);
				scratch->room_id = g_steal_pointer(&room_id);
				if (self->scratch_agents == NULL)
					self->scratch_agents = g_hash_table_new_full(
						g_str_hash, g_str_equal, g_free,
						(GDestroyNotify)scratch_free);
				g_hash_table_insert(self->scratch_agents,
				                    g_strdup(task_id), scratch);
			}

			json_builder_begin_object(builder);
			clawt_daemon_add_string_member(builder, "test", test->name);
			clawt_daemon_add_string_member(builder, "task", task_id);
			clawt_daemon_add_string_member(builder, "agent", scratch_id);
			clawt_daemon_add_string_member(builder, "as", who);
			json_builder_end_object(builder);
			started++;
		}

		json_builder_end_array(builder);
		json_builder_end_object(builder);

		if (started == 0)
			return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
			                           only != NULL
			                               ? "no such test"
			                               : "this skill has no tests: add "
			                                 "tests/<name>.yaml beside its "
			                                 "SKILL.md");

		return clawt_ipc_response_new(request, json_builder_get_root(builder));
	}
}
