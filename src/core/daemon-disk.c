/*
 * daemon-disk.c - What the agents' computers hold in /tmp, and aging it out
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #430: the containers' /tmp held 140 GiB -- full clones and
 * builds made for comparisons -- in their writable layers, where nothing
 * on the host showed it and nothing ever removed it.  Hourly, for every
 * container and VM computer:
 *
 *  - /tmp is measured: on the host when the container has clawtilla's
 *    /tmp mount (<workspace>/tmp), with `du` inside a running machine
 *    that does not; and a container's writable layer with `podman ps
 *    --size`, when podman can say (its size code failed outright on one
 *    file name that was not valid UTF-8, so a failure is "unknown");
 *  - while the agent has no task pending or running, every top-level
 *    entry of /tmp with nothing in it touched for computer.tmp_keep_days
 *    is removed -- from the host, or through `podman exec` / the VM's
 *    exec in a running machine that has no mount yet.  A stopped machine
 *    is never started for it.
 *
 * The measurements are kept here, keyed by agent, and agent.list carries
 * them as `computer_disk`; clawt_container_agent_detail() words them for
 * every client.  All of it runs on a worker.
 */

#include "clawtilla.h"

#include <string.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"

/* How long one podman or exec call of the sweep may take. */
#define DISK_CALL_SECONDS (120)

/* What one agent's computer was found holding. */
typedef struct {
	gint64   tmp_bytes;      /* -1: not measured */
	gint64   layer_bytes;    /* -1: podman could not say */
	gint     tmp_mounted;    /* 1 yes, 0 no, -1 not a container / unknown */
	gint64   warn_bytes;     /* computer.tmp_warn_gb, 0 for never */
	gint64   measured_at;    /* g_get_real_time() */
} DiskState;

/* One computer to look at, and what the worker found. */
typedef struct {
	ClawtComputer *computer;
	gchar         *agent_id;
	gchar         *tmp_dir;      /* the host side, a container's */
	gchar         *name;         /* a container's */
	gchar         *connection;   /* a container's */
	gboolean       container;
	gboolean       running;
	gboolean       sweep;        /* no active task, and a keep set */
	gint64         keep_days;
	gint64         cutoff;       /* seconds since the epoch */
	gint64         warn_bytes;

	/* found */
	DiskState      state;
	guint64        freed;
	guint          removed;
	guint          failed;
} DiskProbe;

static void
disk_probe_free(
	gpointer data
){
	DiskProbe *probe = data;

	g_object_unref(probe->computer);
	g_free(probe->agent_id);
	g_free(probe->tmp_dir);
	g_free(probe->name);
	g_free(probe->connection);
	g_free(probe);
}

/* podman, with the connection, then @rest; %NULL without podman. */
static GStrv
podman_argv(
	const gchar         *connection,
	const gchar * const *rest
){
	g_autofree gchar *podman = clawt_container_limits_find_podman();
	g_auto(GStrv) prefix = NULL;
	GStrvBuilder *builder;
	GStrv argv;

	if (podman == NULL)
		return NULL;

	prefix = clawt_container_limits_podman_prefix(podman, connection);
	builder = g_strv_builder_new();
	g_strv_builder_addv(builder, (const gchar **)prefix);
	g_strv_builder_addv(builder, (const gchar **)rest);
	argv = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);

	return argv;
}

/* Runs @argv; what it printed, or %NULL when it failed (logged). */
static gchar *
run_podman(
	GStrv        argv,
	const gchar *what
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *err = NULL;
	gint status = -1;

	if (argv == NULL)
		return NULL;

	if (!clawt_run_argv_bounded((const gchar * const *)argv,
	                            DISK_CALL_SECONDS, &status, &out, &err,
	                            &error)) {
		g_debug("disk: %s: %s", what, error->message);
		return NULL;
	}

	if (status != 0) {
		g_debug("disk: %s exited %d: %s", what, status,
		        err != NULL ? g_strstrip(err) : "");
		return NULL;
	}

	return g_steal_pointer(&out);
}

/* Whether the container has a bind at /tmp: 1, 0, or -1 for unknown. */
static gint
container_tmp_mounted(
	DiskProbe *probe
){
	const gchar *rest[] = { "container", "inspect", "--format",
	                        "{{range .Mounts}}{{.Destination}} {{end}}",
	                        probe->name, NULL };
	g_auto(GStrv) argv = podman_argv(probe->connection, rest);
	g_autofree gchar *out = run_podman(argv, "inspect");
	g_auto(GStrv) words = NULL;
	guint i;

	if (out == NULL)
		return -1;

	words = g_strsplit(g_strstrip(out), " ", -1);
	for (i = 0; words[i] != NULL; i++) {
		if (strcmp(words[i], "/tmp") == 0)
			return 1;
	}

	return 0;
}

/* The writable layer, from `podman ps --size`; -1 when podman cannot say. */
static gint64
container_layer_bytes(
	DiskProbe *probe
){
	g_autofree gchar *filter = g_strdup_printf("name=^%s$", probe->name);
	const gchar *rest[] = { "ps", "--all", "--size", "--filter", filter,
	                        "--format", "{{.Size}}", NULL };
	g_auto(GStrv) argv = NULL;
	g_autofree gchar *out = NULL;
	gdouble value;
	gchar *end = NULL;
	gint64 unit = 1;

	/*
	 * `{{.Size}}` is podman's own human form, "1.2GB (virtual 3GB)": the
	 * first number and its decimal unit are the writable layer.
	 */
	argv = podman_argv(probe->connection, rest);
	out = run_podman(argv, "ps --size");
	if (out == NULL)
		return -1;

	value = g_ascii_strtod(g_strstrip(out), &end);
	if (end == NULL || end == out)
		return -1;

	if (g_str_has_prefix(end, "kB"))
		unit = 1000;
	else if (g_str_has_prefix(end, "MB"))
		unit = 1000 * 1000;
	else if (g_str_has_prefix(end, "GB"))
		unit = 1000 * 1000 * 1000;
	else if (g_str_has_prefix(end, "TB"))
		unit = (gint64)1000 * 1000 * 1000 * 1000;

	return (gint64)(value * (gdouble)unit);
}

/* argv run in the machine: `podman exec` or the computer's own exec. */
static gchar *
run_inside(
	DiskProbe           *probe,
	const gchar * const *command
){
	if (probe->container) {
		g_autoptr(GStrvBuilder) builder = g_strv_builder_new();
		g_auto(GStrv) rest = NULL;
		g_auto(GStrv) argv = NULL;

		g_strv_builder_add(builder, "exec");
		g_strv_builder_add(builder, probe->name);
		g_strv_builder_addv(builder, (const gchar **)command);
		rest = g_strv_builder_end(builder);
		argv = podman_argv(probe->connection, (const gchar * const *)rest);

		return run_podman(argv, "exec");
	}

	{
		g_autoptr(ClawtExecResult) result = NULL;
		g_autoptr(GError) error = NULL;

		/* Only a machine already up: exec would start a stopped one. */
		if (clawt_computer_get_state(probe->computer) !=
		    CLAWT_COMPUTER_STATE_RUNNING)
			return NULL;

		result = clawt_computer_exec(probe->computer, command, NULL,
		                             DISK_CALL_SECONDS, NULL, &error);
		if (result == NULL || clawt_exec_result_get_exit_status(result) != 0) {
			g_debug("disk: exec in %s's computer: %s", probe->agent_id,
			        error != NULL ? error->message : "it failed");
			return NULL;
		}

		return g_strdup(clawt_exec_result_get_stdout(result));
	}
}

/* On a worker: each computer measured, and swept where it may be. */
static void
disk_in_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	GPtrArray *probes = task_data;
	guint i;

	(void)source;
	(void)cancellable;

	for (i = 0; i < probes->len; i++) {
		DiskProbe *probe = g_ptr_array_index(probes, i);
		gboolean on_host;

		probe->state.tmp_bytes = -1;
		probe->state.layer_bytes = -1;
		probe->state.tmp_mounted = -1;
		probe->state.warn_bytes = probe->warn_bytes;
		probe->state.measured_at = g_get_real_time();

		if (probe->container) {
			probe->state.tmp_mounted = probe->running
				? container_tmp_mounted(probe) : -1;
			/* Stopped: what the host directory holds is what it has. */
			if (probe->state.tmp_mounted < 0 && probe->tmp_dir != NULL &&
			    g_file_test(probe->tmp_dir, G_FILE_TEST_IS_DIR) &&
			    !probe->running)
				probe->state.tmp_mounted = 1;
			probe->state.layer_bytes = container_layer_bytes(probe);
		}

		on_host = probe->state.tmp_mounted == 1 && probe->tmp_dir != NULL;

		/* The sweep, then the measure, so the status shows what is left. */
		if (probe->sweep && on_host) {
			guint skipped = 0;

			if (clawt_disk_age_out(probe->tmp_dir, probe->cutoff,
			                       &probe->freed, &probe->removed,
			                       &skipped))
				probe->failed = skipped;
		} else if (probe->sweep && probe->running) {
			g_auto(GStrv) argv = clawt_disk_guest_age_out_argv(
				probe->keep_days * 24 * 60);
			g_autofree gchar *out = run_inside(
				probe, (const gchar * const *)argv);

			(void)clawt_disk_parse_guest_age_out(out, &probe->freed,
			                                     &probe->removed,
			                                     &probe->failed);
		}

		if (on_host) {
			probe->state.tmp_bytes =
				(gint64)clawt_disk_usage(probe->tmp_dir, NULL);
		} else if (probe->running) {
			const gchar *du[] = CLAWT_DISK_GUEST_DU_ARGV;
			g_autofree gchar *out = run_inside(probe, du);

			if (out != NULL)
				probe->state.tmp_bytes =
					g_ascii_strtoll(out, NULL, 10) * 1024;
		}
	}

	g_task_return_boolean(task, TRUE);
}

/* Back on the loop: the measurements kept, the sweep said. */
static void
on_disk_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ClawtDaemon *self = CLAWT_DAEMON(source);
	GPtrArray *probes = g_task_get_task_data(G_TASK(result));
	guint64 freed = 0;
	guint removed = 0;
	guint i;

	(void)user_data;

	if (self->computer_disk == NULL)
		self->computer_disk = g_hash_table_new_full(g_str_hash, g_str_equal,
		                                            g_free, g_free);

	for (i = 0; i < probes->len; i++) {
		DiskProbe *probe = g_ptr_array_index(probes, i);
		DiskState *kept = g_new(DiskState, 1);
		DiskState *before = g_hash_table_lookup(self->computer_disk,
		                                        probe->agent_id);
		gboolean changed;

		*kept = probe->state;
		changed = before == NULL ||
		          before->tmp_bytes != kept->tmp_bytes ||
		          before->layer_bytes != kept->layer_bytes ||
		          before->tmp_mounted != kept->tmp_mounted;
		g_hash_table_replace(self->computer_disk, g_strdup(probe->agent_id),
		                     kept);

		if (probe->removed > 0 || probe->failed > 0) {
			g_autofree gchar *shown = clawt_disk_format_mib(probe->freed);

			g_message("computer %s: /tmp sweep removed %u entries untouched "
			          "for %" G_GINT64_FORMAT " days (%s)%s",
			          probe->agent_id, probe->removed, probe->keep_days,
			          shown,
			          probe->failed > 0 ? "; some could not be removed"
			                            : "");
		}

		if (kept->warn_bytes > 0 && kept->tmp_bytes > kept->warn_bytes) {
			g_autofree gchar *shown =
				clawt_disk_format_mib((guint64)kept->tmp_bytes);

			g_warning("computer %s: /tmp holds %s, over "
			          "computer.tmp_warn_gb", probe->agent_id, shown);
		}

		freed += probe->freed;
		removed += probe->removed;

		if (changed)
			clawt_event_bus_emit(self->bus, "agent.changed",
			                     probe->agent_id);
	}

	if (removed > 0) {
		g_autofree gchar *shown = clawt_disk_format_mib(freed);

		g_message("computers: the /tmp sweep freed %s in %u entries",
		          shown, removed);
	}

	self->tmp_sweep_running = FALSE;
}

/* Whether @agent_id has a task that is pending or running. */
static gboolean
agent_has_active_task(
	ClawtDaemon *self,
	const gchar *agent_id
){
	g_autoptr(GPtrArray) tasks = NULL;
	guint i;

	if (self->tasks == NULL)
		return FALSE;

	tasks = clawt_task_manager_list(self->tasks, agent_id, FALSE);
	for (i = 0; tasks != NULL && i < tasks->len; i++) {
		if (clawt_task_state_is_active(clawt_task_get_state(
		        g_ptr_array_index(tasks, i))))
			return TRUE;
	}

	return FALSE;
}

gboolean
clawt_daemon_computer_tmp_may_sweep(
	ClawtDaemon *self,
	const gchar *agent_id,
	gint64       keep_days
){
	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	/* Never under a task: its scratch may be the work. */
	return keep_days > 0 && agent_id != NULL &&
	       !agent_has_active_task(self, agent_id);
}

void
clawt_daemon_computers_sweep_tmp(
	ClawtDaemon *self,
	gint64       now
){
	g_autoptr(GPtrArray) probes = NULL;
	g_autoptr(GHashTable) seen = NULL;
	g_autoptr(GTask) task = NULL;
	GMainContext *context;
	GPtrArray *agents;
	guint i;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->agents == NULL || self->tmp_sweep_running)
		return;

	agents = clawt_agent_manager_list(self->agents);
	probes = g_ptr_array_new_with_free_func(disk_probe_free);
	seen = g_hash_table_new(g_direct_hash, g_direct_equal);

	for (i = 0; agents != NULL && i < agents->len; i++) {
		ClawtAgent *agent = g_ptr_array_index(agents, i);
		ClawtComputer *computer = clawt_agent_get_computer(agent);
		ClawtAgentConfig *config = clawt_agent_get_config(agent);
		DiskProbe *probe;
		gboolean container;
		gint64 warn_gb;

		if (computer == NULL || config == NULL)
			continue;

		container = CLAWT_IS_CONTAINER_COMPUTER(computer);

		/* Containers and VMs only: a distrobox's /tmp is the host's. */
		if ((!container && !CLAWT_IS_VM_COMPUTER(computer)) ||
		    !g_hash_table_add(seen, computer))
			continue;

		probe = g_new0(DiskProbe, 1);
		probe->computer = g_object_ref(computer);
		probe->agent_id = g_strdup(clawt_agent_get_id(agent));
		probe->container = container;
		probe->running = clawt_computer_get_state(computer) ==
		                 CLAWT_COMPUTER_STATE_RUNNING;
		probe->keep_days = clawt_agent_config_get_int(
			config, "computer.tmp_keep_days");
		probe->cutoff = now - probe->keep_days * 24 * 60 * 60;
		warn_gb = clawt_agent_config_get_int(config, "computer.tmp_warn_gb");
		probe->warn_bytes = (warn_gb > 0)
			? warn_gb * 1024 * 1024 * 1024 : 0;

		probe->sweep = clawt_daemon_computer_tmp_may_sweep(
			self, probe->agent_id, probe->keep_days);

		if (container) {
			ClawtContainerComputer *box = CLAWT_CONTAINER_COMPUTER(computer);

			probe->tmp_dir = g_strdup(
				clawt_container_computer_get_tmp_dir(box));
			probe->name = g_strdup(clawt_container_computer_get_name(box));
			probe->connection = g_strdup(
				clawt_container_computer_get_connection(box));
		}

		g_ptr_array_add(probes, probe);
	}

	if (probes->len == 0)
		return;

	self->tmp_sweep_running = TRUE;

	context = (self->main_context != NULL) ? self->main_context
	                                       : g_main_context_default();
	g_main_context_push_thread_default(context);
	task = g_task_new(self, NULL, on_disk_done, NULL);
	g_main_context_pop_thread_default(context);
	g_task_set_source_tag(task, clawt_daemon_computers_sweep_tmp);
	g_task_set_task_data(task, g_steal_pointer(&probes),
	                     (GDestroyNotify)g_ptr_array_unref);
	g_task_run_in_thread(task, disk_in_thread);
}

gboolean
clawt_daemon_computers_tmp_sweep_running(
	ClawtDaemon *self
){
	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	return self->tmp_sweep_running;
}

void
clawt_daemon_add_computer_disk(
	ClawtDaemon *self,
	JsonBuilder *builder,
	const gchar *agent_id
){
	DiskState *state;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->computer_disk == NULL || agent_id == NULL ||
	    (state = g_hash_table_lookup(self->computer_disk, agent_id)) == NULL)
		return;

	json_builder_set_member_name(builder, "computer_disk");
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "tmp_bytes");
	json_builder_add_int_value(builder, state->tmp_bytes);
	json_builder_set_member_name(builder, "layer_bytes");
	json_builder_add_int_value(builder, state->layer_bytes);
	json_builder_set_member_name(builder, "tmp_mounted");
	if (state->tmp_mounted < 0)
		json_builder_add_null_value(builder);
	else
		json_builder_add_boolean_value(builder, state->tmp_mounted == 1);
	json_builder_set_member_name(builder, "warn_bytes");
	json_builder_add_int_value(builder, state->warn_bytes);
	json_builder_set_member_name(builder, "measured_at");
	json_builder_add_int_value(builder, state->measured_at);
	json_builder_end_object(builder);
}
