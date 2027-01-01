/*
 * test-container-keep.c - A kept container survives a daemon restart
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #21: every computer object starts ABSENT, so the first start
 * after a daemon restart provisioned, collided with the container that
 * was there all along, and removed it -- every kept container destroyed,
 * with everything installed in it.  These drive a fresh
 * ClawtContainerComputer against a fake podman: the real podomation
 * container module on one side of a unix socket, a scripted libpod API
 * on the other, and a fake `podman` on PATH for the inspect the
 * adoption compares with.  No podman is needed, and none is touched.
 *
 * The comparison itself is also tested as data, through
 * clawt_container_computer_compare(), since a false "differs" is the
 * failure that destroys containers.
 */

#include <clawtilla.h>

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>

#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

/* ── A container as `podman container inspect` prints it ──────────── */

/*
 * @image, @label, the one bind mount (@source at /data/source, rw), and
 * the default command.  The shape is podman's, trimmed to the members
 * the comparison reads.
 */
static gchar *
inspect_json(
	const gchar *image,
	const gchar *label,
	const gchar *source,
	const gchar *destination,
	gboolean     rw
){
	return g_strdup_printf(
		"[{\"Id\":\"abc123\",\"Name\":\"clawt-keeper\","
		"\"Image\":\"0123456789abcdef\",\"ImageName\":\"%s\","
		"\"ProcessLabel\":\"%s\","
		"\"Mounts\":[{\"Type\":\"bind\",\"Source\":\"%s\","
		"\"Destination\":\"%s\",\"Driver\":\"\",\"Mode\":\"\","
		"\"Options\":[\"rbind\"],\"RW\":%s,\"Propagation\":\"rprivate\"}],"
		"\"Config\":{\"Cmd\":[\"sleep\",\"infinity\"]},"
		"\"State\":{\"Status\":\"exited\"}}]",
		image, label, source, destination, rw ? "true" : "false");
}

/* A read-write bind of @source at @target. */
static ClawtMount *
rw_mount(
	const gchar *source,
	const gchar *target
){
	ClawtMount *mount = clawt_mount_new(source, target);

	clawt_mount_set_mode(mount, CLAWT_MOUNT_MODE_RW);

	return mount;
}

/* A container computer with one rw bind of @source at /data/source. */
static ClawtComputer *
keeper_new(
	ClawtPodBridge *bridge,
	const gchar    *source
){
	ClawtComputer *computer;
	g_autoptr(ClawtMount) mount = NULL;

	computer = clawt_container_computer_new(
		"keeper", bridge, "registry.fedoraproject.org/fedora:44");
	clawt_container_computer_set_keep(CLAWT_CONTAINER_COMPUTER(computer),
	                                  TRUE);

	if (source != NULL) {
		mount = rw_mount(source, "/data/source");
		clawt_computer_add_mount(computer, mount);
	}

	return computer;
}

/* ── The comparison, as data ───────────────────────────────────────── */

/* What compare() says for @inspected, asserting it could tell. */
static gchar *
reason_for(
	ClawtComputer *computer,
	const gchar   *inspected
){
	g_autoptr(GError) error = NULL;
	gchar *reason = NULL;

	g_assert_true(clawt_container_computer_compare(
		CLAWT_CONTAINER_COMPUTER(computer), inspected, &reason, &error));
	g_assert_no_error(error);

	return reason;
}

/*
 * The same container is kept: an image named as podman resolved it, a
 * mount whose source is spelled differently but is the same directory,
 * and a level that matches.
 */
static void
test_compare_matching_is_kept(
	void
){
	g_autoptr(ClawtPodBridge) bridge = clawt_pod_bridge_new(NULL);
	g_autoptr(ClawtComputer) computer = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("clawt-keep-XXXXXX", NULL);
	g_autofree gchar *spelled = NULL;
	g_autofree gchar *inspected = NULL;
	g_autofree gchar *reason = NULL;

	computer = keeper_new(bridge, dir);
	clawt_container_computer_set_selinux_level(
		CLAWT_CONTAINER_COMPUTER(computer), "s0:c1,c2");

	/* Exactly as configured. */
	inspected = inspect_json("registry.fedoraproject.org/fedora:44",
	                         "system_u:system_r:container_t:s0:c1,c2", dir,
	                         "/data/source", TRUE);
	reason = reason_for(computer, inspected);
	g_assert_null(reason);
	g_clear_pointer(&inspected, g_free);

	/* A trailing slash and a "." are the same directory. */
	spelled = g_strdup_printf("%s/./", dir);
	inspected = inspect_json("registry.fedoraproject.org/fedora:44",
	                         "system_u:system_r:container_t:s0:c1,c2",
	                         spelled, "/data/source/", TRUE);
	reason = reason_for(computer, inspected);
	g_assert_null(reason);
	g_clear_pointer(&inspected, g_free);

	clawt_test_remove_tree(dir);
}

/*
 * A short image name is the same image as the one podman resolved it
 * to, and a missing tag is ":latest".  A false "differs" here would
 * destroy the container at every start.
 */
static void
test_compare_image_names(
	void
){
	g_autoptr(ClawtPodBridge) bridge = clawt_pod_bridge_new(NULL);
	struct {
		const gchar *configured;
		const gchar *podman;
		gboolean     same;
	} cases[] = {
		{ "fedora:44", "registry.fedoraproject.org/fedora:44", TRUE },
		{ "fedora", "docker.io/library/fedora:latest", TRUE },
		{ "registry.fedoraproject.org/fedora:44",
		  "registry.fedoraproject.org/fedora:44", TRUE },
		{ "localhost:5000/tools", "localhost:5000/tools:latest", TRUE },
		{ "fedora:44", "registry.fedoraproject.org/fedora:45", FALSE },
		{ "fedora:44", "docker.io/library/debian:12", FALSE },
		/* Not on a '/' boundary: a different image. */
		{ "fedora:44", "registry.example/myfedora:44", FALSE },
	};
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(ClawtComputer) computer = clawt_container_computer_new(
			"keeper", bridge, cases[i].configured);
		g_autofree gchar *inspected = g_strdup_printf(
			"[{\"ImageName\":\"%s\",\"Mounts\":[]}]", cases[i].podman);
		g_autofree gchar *reason = reason_for(computer, inspected);

		g_test_message("%s vs %s", cases[i].configured, cases[i].podman);

		if (cases[i].same) {
			g_assert_null(reason);
		} else {
			g_assert_nonnull(reason);
			g_assert_nonnull(strstr(reason, "image changed"));
		}
	}
}

/* Each mount change is named: added, removed, and changed in place. */
static void
test_compare_mounts(
	void
){
	g_autoptr(ClawtPodBridge) bridge = clawt_pod_bridge_new(NULL);
	g_autoptr(ClawtComputer) computer = NULL;
	g_autoptr(ClawtMount) extra = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("clawt-keep-XXXXXX", NULL);
	g_autofree gchar *other = g_dir_make_tmp("clawt-keep-XXXXXX", NULL);
	g_autofree gchar *inspected = NULL;
	g_autofree gchar *reason = NULL;
	const gchar *image = "registry.fedoraproject.org/fedora:44";

	computer = keeper_new(bridge, dir);
	extra = rw_mount(other, "/data/foo");
	clawt_computer_add_mount(computer, extra);

	/* The container has /data/source only: /data/foo was added. */
	inspected = inspect_json(image, "", dir, "/data/source", TRUE);
	reason = reason_for(computer, inspected);
	g_assert_cmpstr(reason, ==, "mounts changed (+/data/foo)");
	g_clear_pointer(&inspected, g_free);
	g_clear_pointer(&reason, g_free);

	/* A different source at the same place, and an extra one podman has. */
	inspected = g_strdup_printf(
		"[{\"ImageName\":\"%s\",\"Mounts\":["
		"{\"Type\":\"bind\",\"Source\":\"%s\",\"Destination\":\"/data/source\","
		"\"RW\":true},"
		"{\"Type\":\"bind\",\"Source\":\"%s\",\"Destination\":\"/data/foo\","
		"\"RW\":true},"
		"{\"Type\":\"bind\",\"Source\":\"/srv/old\",\"Destination\":\"/old\","
		"\"RW\":true},"
		"{\"Type\":\"volume\",\"Name\":\"cache\",\"Source\":\"/var/lib/x\","
		"\"Destination\":\"/cache\",\"RW\":true}]}]",
		image, other, other);
	reason = reason_for(computer, inspected);
	g_assert_cmpstr(reason, ==, "mounts changed (~/data/source, -/old)");
	g_clear_pointer(&inspected, g_free);
	g_clear_pointer(&reason, g_free);

	/* Read-only in the container, read-write in the config. */
	inspected = g_strdup_printf(
		"[{\"ImageName\":\"%s\",\"Mounts\":["
		"{\"Type\":\"bind\",\"Source\":\"%s\",\"Destination\":\"/data/source\","
		"\"RW\":false},"
		"{\"Type\":\"bind\",\"Source\":\"%s\",\"Destination\":\"/data/foo\","
		"\"RW\":true}]}]",
		image, dir, other);
	reason = reason_for(computer, inspected);
	g_assert_cmpstr(reason, ==, "mounts changed (~/data/source)");
	g_clear_pointer(&inspected, g_free);
	g_clear_pointer(&reason, g_free);

	/* No Mounts member at all is "cannot tell", never "all removed". */
	inspected = g_strdup_printf("[{\"ImageName\":\"%s\"}]", image);
	reason = reason_for(computer, inspected);
	g_assert_null(reason);

	clawt_test_remove_tree(dir);
	clawt_test_remove_tree(other);
}

/*
 * The SELinux level: a differing one is a reason, podman's random pair
 * (no level wanted) accepts any, and a host without SELinux cannot be
 * compared.  The command, which podman also fixes at create, too.
 */
static void
test_compare_level_and_command(
	void
){
	g_autoptr(ClawtPodBridge) bridge = clawt_pod_bridge_new(NULL);
	g_autoptr(ClawtComputer) computer = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("clawt-keep-XXXXXX", NULL);
	g_autofree gchar *inspected = NULL;
	g_autofree gchar *reason = NULL;
	const gchar *image = "registry.fedoraproject.org/fedora:44";

	computer = keeper_new(bridge, dir);
	inspected = inspect_json(image, "system_u:system_r:container_t:s0:c7,c9",
	                         dir, "/data/source", TRUE);

	/* Random pair wanted: whatever the container has is fine. */
	reason = reason_for(computer, inspected);
	g_assert_null(reason);

	clawt_container_computer_set_selinux_level(
		CLAWT_CONTAINER_COMPUTER(computer), "s0:c1,c2");
	reason = reason_for(computer, inspected);
	g_assert_cmpstr(reason, ==, "SELinux level changed (s0:c7,c9, the config "
	                            "wants s0:c1,c2)");
	g_clear_pointer(&reason, g_free);
	g_clear_pointer(&inspected, g_free);

	/* No SELinux on the host: an empty label cannot disagree. */
	inspected = inspect_json(image, "", dir, "/data/source", TRUE);
	reason = reason_for(computer, inspected);
	g_assert_null(reason);
	g_clear_pointer(&inspected, g_free);

	/* A different command, and several reasons joined. */
	clawt_container_computer_set_command(CLAWT_CONTAINER_COMPUTER(computer),
	                                     "/sbin/init");
	inspected = inspect_json("docker.io/library/debian:12",
	                         "system_u:system_r:container_t:s0:c1,c2", dir,
	                         "/data/source", TRUE);
	reason = reason_for(computer, inspected);
	g_assert_cmpstr(reason, ==,
	                "image changed (docker.io/library/debian:12, the config "
	                "wants registry.fedoraproject.org/fedora:44); command "
	                "changed (the config wants [\"/sbin/init\"])");

	clawt_test_remove_tree(dir);
}

/* Something that is not podman's inspect is "could not tell". */
static void
test_compare_unreadable(
	void
){
	g_autoptr(ClawtPodBridge) bridge = clawt_pod_bridge_new(NULL);
	g_autoptr(ClawtComputer) computer = keeper_new(bridge, NULL);
	g_autoptr(GError) error = NULL;
	gchar *reason = NULL;

	g_assert_false(clawt_container_computer_compare(
		CLAWT_CONTAINER_COMPUTER(computer), "not json", &reason, &error));
	g_assert_nonnull(error);
	g_assert_null(reason);
	g_clear_error(&error);

	g_assert_false(clawt_container_computer_compare(
		CLAWT_CONTAINER_COMPUTER(computer), "[]", &reason, &error));
	g_assert_nonnull(error);
	g_assert_null(reason);
}

/* ── A fake podman, both halves ────────────────────────────────────── */

/*
 * Where the fake `podman` lives, put first on PATH once, in main(),
 * before any thread exists: setenv() is not thread-safe, and the
 * container module's event source is a thread.
 */
static gchar *cli_dir = NULL;

/* The longest a create is held, by a test whose daemon waits for it. */
#define CREATE_HELD_SECONDS (20)

/*
 * The libpod API on a unix socket, answering one container's worth of
 * requests from a few flags, and counting what it was asked to do: the
 * assertions are that an adoption creates and removes nothing.
 *
 * @inspect_fails makes the inspect the reconcile asks answer 500 -- a
 * podman that cannot be asked -- so the create's "already in use" path
 * is reachable.
 */
typedef struct {
	gchar           *dir;
	gchar           *socket;
	gchar           *uri;
	gchar           *cli_json;
	gchar           *cli_fail;
	GSocketListener *listener;
	GCancellable    *cancel;
	GThread         *thread;

	GMutex           lock;
	gboolean         exists;
	gboolean         inspect_fails;
	guint            creates;
	guint            removes;
	guint            starts;
	guint            inspects;

	/* The last create's body, whether one is held, a refused remove. */
	gchar           *created;
	gint             create_held;    /* atomic: a create waits on this */
	guint            streams;    /* event streams asked for */
	gboolean         remove_fails;

	/* An exec's start writes nothing for this long, then "done". */
	guint            exec_quiet_ms;
	guint            execs;
} Podman;

/* One HTTP reply with a JSON body, or none. */
static gchar *
http_reply(
	gint         status,
	const gchar *json
){
	return g_strdup_printf("HTTP/1.1 %d X\r\n"
	                       "Content-Type: application/json\r\n"
	                       "Content-Length: %" G_GSIZE_FORMAT "\r\n"
	                       "Connection: close\r\n\r\n%s",
	                       status, json != NULL ? strlen(json) : 0,
	                       json != NULL ? json : "");
}

static gchar *
podman_answer(
	Podman      *podman,
	const gchar *method,
	const gchar *path
){
	static const gchar *missing =
		"{\"cause\":\"no such container\","
		"\"message\":\"no container with name or ID found\","
		"\"response\":404}";
	gchar *reply;

	g_mutex_lock(&podman->lock);

	/* An exec: its create and, once it has run, its inspect. */
	if (g_strcmp0(method, "POST") == 0 &&
	    strstr(path, "/libpod/containers/") != NULL &&
	    g_str_has_suffix(path, "/exec")) {
		podman->execs++;
		reply = http_reply(201, "{\"Id\":\"exec0001\"}");
	} else if (g_strcmp0(method, "GET") == 0 &&
	           g_str_has_suffix(path, "/libpod/exec/exec0001/json")) {
		reply = http_reply(200, "{\"ExitCode\":0,\"Running\":false}");
	} else if (g_strcmp0(method, "GET") == 0 &&
	    g_str_has_suffix(path, "/json") &&
	    strstr(path, "/libpod/containers/") != NULL &&
	    !g_str_has_suffix(path, "/containers/json")) {
		podman->inspects++;

		if (podman->inspect_fails)
			reply = http_reply(500, "{\"cause\":\"busy\","
			                        "\"message\":\"podman is busy\"}");
		else if (podman->exists)
			reply = http_reply(200,
				"{\"Id\":\"abc123\",\"Name\":\"clawt-keeper\","
				"\"Image\":\"0123456789abcdef\","
				"\"State\":{\"Status\":\"exited\",\"Pid\":0}}");
		else
			reply = http_reply(404, missing);
	} else if (g_strcmp0(method, "POST") == 0 &&
	           g_str_has_suffix(path, "/libpod/containers/create")) {
		if (podman->exists) {
			reply = http_reply(500,
				"{\"cause\":\"that name is already in use\","
				"\"message\":\"creating container storage: the container "
				"name \\\"clawt-keeper\\\" is already in use by abc123. You "
				"have to remove that container to be able to reuse that "
				"name: that name is already in use\"}");
		} else {
			podman->exists = TRUE;
			podman->creates++;
			reply = http_reply(201, "{\"Id\":\"fresh0001\",\"Warnings\":[]}");
		}
	} else if (g_strcmp0(method, "DELETE") == 0 &&
	           strstr(path, "/libpod/containers/") != NULL) {
		if (podman->remove_fails) {
			reply = http_reply(500, "{\"cause\":\"storage is busy\","
			                        "\"message\":\"storage is busy\"}");
		} else if (podman->exists) {
			podman->exists = FALSE;
			podman->removes++;
			reply = http_reply(200, "[{\"Id\":\"abc123\"}]");
		} else {
			reply = http_reply(404, missing);
		}
	} else if (g_strcmp0(method, "POST") == 0 &&
	           g_str_has_suffix(path, "/start")) {
		podman->starts++;
		reply = podman->exists ? http_reply(204, NULL)
		                       : http_reply(404, missing);
	} else if (g_strcmp0(method, "POST") == 0 &&
	           g_str_has_suffix(path, "/stop")) {
		reply = podman->exists ? http_reply(204, NULL)
		                       : http_reply(404, missing);
	} else {
		/* The module's event stream, and anything else: nothing here. */
		if (strstr(path, "/libpod/events") != NULL)
			podman->streams++;
		reply = http_reply(404, missing);
	}

	g_mutex_unlock(&podman->lock);

	return reply;
}

static gpointer
podman_serve(
	gpointer data
){
	Podman *podman = data;

	for (;;) {
		g_autoptr(GSocketConnection) conn = NULL;
		g_autoptr(GDataInputStream) in = NULL;
		g_autofree gchar *request = NULL;
		g_autofree gchar *reply = NULL;
		g_auto(GStrv) words = NULL;
		gsize length = 0;
		gchar *line;

		conn = g_socket_listener_accept(podman->listener, NULL,
		                                podman->cancel, NULL);
		if (conn == NULL)
			break;

		in = g_data_input_stream_new(
			g_io_stream_get_input_stream(G_IO_STREAM(conn)));
		g_data_input_stream_set_newline_type(in,
		                                     G_DATA_STREAM_NEWLINE_TYPE_ANY);
		g_filter_input_stream_set_close_base_stream(
			G_FILTER_INPUT_STREAM(in), FALSE);

		/* The request line and headers, to the blank line. */
		while ((line = g_data_input_stream_read_line(in, NULL, NULL,
		                                             NULL)) != NULL) {
			gboolean blank = (*line == '\0');

			if (request == NULL)
				request = g_strdup(line);
			else if (g_ascii_strncasecmp(line, "Content-Length:", 15) == 0)
				length = (gsize)g_ascii_strtoull(line + 15, NULL, 10);

			g_free(line);

			if (blank)
				break;
		}

		/*
		 * And the body, kept for a create and dropped otherwise:
		 * closing with it unread resets the connection under the reply.
		 */
		words = g_strsplit(request != NULL ? request : "", " ", 3);

		if (length > 0) {
			g_autofree gchar *body = g_malloc0(length + 1);
			gsize got = 0;

			g_input_stream_read_all(G_INPUT_STREAM(in), body, length, &got,
			                        NULL, NULL);

			if (words[0] != NULL && words[1] != NULL &&
			    g_str_has_suffix(words[1], "/libpod/containers/create")) {
				gint64 held_until = g_get_monotonic_time() +
				                    CREATE_HELD_SECONDS * G_USEC_PER_SEC;

				/*
				 * Until the test lets it go.  Not for ever: a loop
				 * that waits for this could not.
				 */
				while (g_atomic_int_get(&podman->create_held) &&
				       !g_cancellable_is_cancelled(podman->cancel) &&
				       g_get_monotonic_time() < held_until)
					g_usleep(1000);
				g_mutex_lock(&podman->lock);
				g_free(podman->created);
				podman->created = g_steal_pointer(&body);
				g_mutex_unlock(&podman->lock);
			}
		}

		/*
		 * An exec's start: podman hijacks the connection and streams the
		 * command's output down it, multiplexed.  Headers at once, then
		 * nothing for exec_quiet_ms -- a quiet command -- then "done" on
		 * stdout and the end.  The quiet is waited out in slices, so a
		 * stop is never held up by it.
		 */
		if (words[0] != NULL && words[1] != NULL &&
		    g_str_has_suffix(words[1], "/libpod/exec/exec0001/start")) {
			static const gchar head[] =
				"HTTP/1.1 200 OK\r\n"
				"Content-Type: application/vnd.docker.raw-stream\r\n"
				"\r\n";
			static const guint8 frame[] = {
				1, 0, 0, 0, 0, 0, 0, 5, 'd', 'o', 'n', 'e', '\n'
			};
			GOutputStream *out =
				g_io_stream_get_output_stream(G_IO_STREAM(conn));
			guint waited = 0;

			g_output_stream_write_all(out, head, strlen(head), NULL,
			                          NULL, NULL);
			g_output_stream_flush(out, NULL, NULL);
			while (waited < podman->exec_quiet_ms &&
			       !g_cancellable_is_cancelled(podman->cancel)) {
				g_usleep(50 * 1000);
				waited += 50;
			}
			g_output_stream_write_all(out, frame, sizeof frame, NULL,
			                          NULL, NULL);
			g_io_stream_close(G_IO_STREAM(conn), NULL, NULL);
			continue;
		}

		reply = podman_answer(podman, words[0],
		                      (words[0] != NULL && words[1] != NULL)
		                      ? words[1] : "");

		g_output_stream_write_all(
			g_io_stream_get_output_stream(G_IO_STREAM(conn)), reply,
			strlen(reply), NULL, NULL, NULL);
		g_io_stream_close(G_IO_STREAM(conn), NULL, NULL);
	}

	return NULL;
}

/*
 * The `podman` the adoption runs for `container inspect`: a script in
 * @cli_dir that prints this fake's cli.json, or fails when its cli.fail
 * exists.  Absolute
 * paths throughout, since the daemon runs it with an allowlisted
 * environment.
 */
static void
podman_cli_write(
	Podman *podman
){
	g_autofree gchar *script = NULL;
	g_autofree gchar *path = g_build_filename(cli_dir, "podman", NULL);
	g_autoptr(GError) error = NULL;

	script = g_strdup_printf(
		"#!/bin/sh\n"
		"if [ -e '%s' ]; then echo 'Error: inspect failed' >&2; exit 125; fi\n"
		"exec /usr/bin/cat '%s'\n",
		podman->cli_fail, podman->cli_json);

	g_assert_true(g_file_set_contents(path, script, -1, &error));
	g_assert_no_error(error);
	g_assert_cmpint(g_chmod(path, 0755), ==, 0);
}

static void
podman_cli_says(
	Podman      *podman,
	const gchar *json
){
	g_autoptr(GError) error = NULL;

	g_assert_true(g_file_set_contents(podman->cli_json, json, -1, &error));
	g_assert_no_error(error);
}

static Podman *
podman_start(
	void
){
	Podman *podman = g_new0(Podman, 1);
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(GError) error = NULL;

	g_mutex_init(&podman->lock);
	podman->dir = g_dir_make_tmp("clawt-keep-podman-XXXXXX", NULL);
	g_assert_nonnull(podman->dir);
	podman->socket = g_build_filename(podman->dir, "podman.sock", NULL);
	podman->uri = g_strdup_printf("unix://%s", podman->socket);
	podman->cli_json = g_build_filename(podman->dir, "cli.json", NULL);
	podman->cli_fail = g_build_filename(podman->dir, "cli.fail", NULL);
	podman_cli_write(podman);
	podman_cli_says(podman, "[]");

	podman->cancel = g_cancellable_new();
	podman->listener = g_socket_listener_new();
	address = g_unix_socket_address_new(podman->socket);
	g_socket_listener_add_address(podman->listener, address,
	                              G_SOCKET_TYPE_STREAM,
	                              G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL,
	                              &error);
	g_assert_no_error(error);
	podman->thread = g_thread_new("fake-podman", podman_serve, podman);

	return podman;
}

static void
podman_stop(
	Podman *podman
){
	g_cancellable_cancel(podman->cancel);
	g_thread_join(podman->thread);
	g_socket_listener_close(podman->listener);
	g_object_unref(podman->listener);
	g_object_unref(podman->cancel);

	clawt_test_remove_tree(podman->dir);
	g_mutex_clear(&podman->lock);
	g_free(podman->cli_json);
	g_free(podman->cli_fail);
	g_free(podman->created);
	g_free(podman->dir);
	g_free(podman->socket);
	g_free(podman->uri);
	g_free(podman);
}

/*
 * A fresh computer object -- what a daemon restart builds -- bound to
 * the fake podman, or NULL with the test skipped when podomation's
 * container module has not been built.
 */
static ClawtComputer *
fresh_keeper(
	Podman          *podman,
	ClawtPodBridge **bridge,
	const gchar     *source
){
	ClawtComputer *computer;

	*bridge = clawt_pod_bridge_new(CLAWT_TEST_POD_MODULE_DIR);

	/*
	 * Loaded for the fake's socket and never the default connection,
	 * which would start the module's event source against whatever
	 * podman this machine has.
	 */
	if (!clawt_pod_bridge_load_module_for(*bridge, "container", podman->uri,
	                                      NULL)) {
		g_test_skip("podomation's container module has not been built");
		return NULL;
	}

	computer = keeper_new(*bridge, source);
	clawt_container_computer_set_connection(
		CLAWT_CONTAINER_COMPUTER(computer), podman->uri);

	return computer;
}

/* Every message the library logs, for asserting the one that matters. */
static void
capture_messages(
	const gchar    *log_domain,
	GLogLevelFlags  log_level,
	const gchar    *message,
	gpointer        user_data
){
	GPtrArray *seen = user_data;

	(void)log_domain;
	(void)log_level;

	g_ptr_array_add(seen, g_strdup(message));
}

/* How many of @seen match @pattern. */
static guint
messages_matching(
	GPtrArray   *seen,
	const gchar *pattern
){
	guint count = 0;
	guint i;

	for (i = 0; i < seen->len; i++) {
		if (g_pattern_match_simple(pattern, g_ptr_array_index(seen, i)))
			count++;
	}

	return count;
}

/*
 * Warnings the library logs, collected rather than expected.
 * g_test_expect_message() makes every other message fatal, g_info()
 * included, and podomation's container event thread logs one whenever
 * its stream to the fake podman fails -- at a moment the test does not
 * choose, so the expectation failed the test only when that line landed
 * inside the window.  Collect the domain's warnings instead, with only
 * errors fatal meanwhile.
 */
typedef struct {
	guint          handler;
	GLogLevelFlags fatal;
} WarningCapture;

static void
start_capturing_warnings(
	WarningCapture *capture,
	GPtrArray      *seen
){
	capture->fatal = g_log_set_always_fatal(G_LOG_LEVEL_ERROR);
	capture->handler = g_log_set_handler(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
	                                     capture_messages, seen);
}

static void
stop_capturing_warnings(
	WarningCapture *capture
){
	g_log_remove_handler(G_LOG_DOMAIN, capture->handler);
	g_log_set_always_fatal(capture->fatal);
}

/* ── Adoption against the fake ─────────────────────────────────────── */

/*
 * The ticket's case.  A kept container is there, matching its config;
 * a fresh object starts it.  It is adopted: no create, no remove, the
 * adopted id is the one podman named, and nothing is reported as
 * recreated.
 */
static void
test_adopt_matching_container(
	void
){
	g_autoptr(ClawtPodBridge) bridge = NULL;
	g_autoptr(ClawtComputer) computer = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) seen = g_ptr_array_new_with_free_func(g_free);
	g_autofree gchar *dir = g_dir_make_tmp("clawt-keep-XXXXXX", NULL);
	g_autofree gchar *inspected = NULL;
	Podman *podman = podman_start();
	guint handler;

	podman->exists = TRUE;
	inspected = inspect_json("registry.fedoraproject.org/fedora:44",
	                         "system_u:system_r:container_t:s0:c1,c2", dir,
	                         "/data/source", TRUE);
	podman_cli_says(podman, inspected);

	computer = fresh_keeper(podman, &bridge, dir);
	if (computer == NULL)
		goto out;

	clawt_container_computer_set_selinux_level(
		CLAWT_CONTAINER_COMPUTER(computer), "s0:c1,c2");
	g_assert_cmpint(clawt_computer_get_state(computer), ==,
	                CLAWT_COMPUTER_STATE_ABSENT);

	handler = g_log_set_handler(G_LOG_DOMAIN, G_LOG_LEVEL_MESSAGE,
	                            capture_messages, seen);
	g_assert_true(clawt_computer_start(computer, &error));
	g_log_remove_handler(G_LOG_DOMAIN, handler);
	g_assert_no_error(error);

	g_assert_cmpuint(podman->creates, ==, 0);
	g_assert_cmpuint(podman->removes, ==, 0);
	g_assert_cmpuint(podman->starts, ==, 1);
	g_assert_true(podman->exists);
	g_assert_cmpint(clawt_computer_get_state(computer), ==,
	                CLAWT_COMPUTER_STATE_RUNNING);
	g_assert_cmpstr(clawt_container_computer_get_container_id(
	                    CLAWT_CONTAINER_COMPUTER(computer)), ==, "abc123");
	g_assert_null(clawt_container_computer_get_last_recreate(
	    CLAWT_CONTAINER_COMPUTER(computer)));
	g_assert_cmpuint(messages_matching(seen, "*adopted the existing*"), ==,
	                 1);
	g_assert_cmpuint(messages_matching(seen, "recreating *"), ==, 0);

out:
	podman_stop(podman);
	clawt_test_remove_tree(dir);
}

/*
 * The kept container no longer matches: a mount was added to the
 * config.  Exactly one remove and one create, one g_message naming the
 * container and the reason, and the same reason kept for the Fleet page.
 */
static void
test_recreate_when_mounts_changed(
	void
){
	g_autoptr(ClawtPodBridge) bridge = NULL;
	g_autoptr(ClawtComputer) computer = NULL;
	g_autoptr(ClawtMount) extra = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) seen = g_ptr_array_new_with_free_func(g_free);
	g_autofree gchar *dir = g_dir_make_tmp("clawt-keep-XXXXXX", NULL);
	g_autofree gchar *other = g_dir_make_tmp("clawt-keep-XXXXXX", NULL);
	g_autofree gchar *inspected = NULL;
	const gchar *note;
	Podman *podman = podman_start();
	guint handler;

	podman->exists = TRUE;
	inspected = inspect_json("registry.fedoraproject.org/fedora:44", "", dir,
	                         "/data/source", TRUE);
	podman_cli_says(podman, inspected);

	computer = fresh_keeper(podman, &bridge, dir);
	if (computer == NULL)
		goto out;

	extra = rw_mount(other, "/data/foo");
	clawt_computer_add_mount(computer, extra);

	handler = g_log_set_handler(G_LOG_DOMAIN, G_LOG_LEVEL_MESSAGE,
	                            capture_messages, seen);
	g_assert_true(clawt_computer_start(computer, &error));
	g_log_remove_handler(G_LOG_DOMAIN, handler);
	g_assert_no_error(error);

	g_assert_cmpuint(podman->removes, ==, 1);
	g_assert_cmpuint(podman->creates, ==, 1);
	g_assert_cmpint(clawt_computer_get_state(computer), ==,
	                CLAWT_COMPUTER_STATE_RUNNING);
	g_assert_cmpstr(clawt_container_computer_get_container_id(
	                    CLAWT_CONTAINER_COMPUTER(computer)), ==, "fresh0001");
	g_assert_cmpuint(messages_matching(
	                     seen, "recreating clawt-keeper: mounts changed "
	                           "(+/data/foo)"), ==, 1);
	g_assert_cmpuint(messages_matching(seen, "recreating *"), ==, 1);

	note = clawt_container_computer_get_last_recreate(
		CLAWT_CONTAINER_COMPUTER(computer));
	g_assert_nonnull(note);
	g_assert_true(g_pattern_match_simple(
		"recreated clawt-keeper at *: mounts changed (+/data/foo)", note));

	/* A second start of the same object has nothing more to do. */
	g_assert_true(clawt_computer_start(computer, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(podman->removes, ==, 1);
	g_assert_cmpuint(podman->creates, ==, 1);

out:
	podman_stop(podman);
	clawt_test_remove_tree(dir);
	clawt_test_remove_tree(other);
}

/* A different image is a recreate too, and says which. */
static void
test_recreate_when_image_changed(
	void
){
	g_autoptr(ClawtPodBridge) bridge = NULL;
	g_autoptr(ClawtComputer) computer = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) seen = g_ptr_array_new_with_free_func(g_free);
	g_autofree gchar *dir = g_dir_make_tmp("clawt-keep-XXXXXX", NULL);
	g_autofree gchar *inspected = NULL;
	Podman *podman = podman_start();
	guint handler;

	podman->exists = TRUE;
	inspected = inspect_json("docker.io/library/debian:12", "", dir,
	                         "/data/source", TRUE);
	podman_cli_says(podman, inspected);

	computer = fresh_keeper(podman, &bridge, dir);
	if (computer == NULL)
		goto out;

	handler = g_log_set_handler(G_LOG_DOMAIN, G_LOG_LEVEL_MESSAGE,
	                            capture_messages, seen);
	g_assert_true(clawt_computer_start(computer, &error));
	g_log_remove_handler(G_LOG_DOMAIN, handler);
	g_assert_no_error(error);

	g_assert_cmpuint(podman->removes, ==, 1);
	g_assert_cmpuint(podman->creates, ==, 1);
	g_assert_cmpuint(messages_matching(
	                     seen, "recreating clawt-keeper: image changed "
	                           "(docker.io/library/debian:12, *"), ==, 1);

out:
	podman_stop(podman);
	clawt_test_remove_tree(dir);
}

/*
 * keep: false is what it was: a container an earlier run left is
 * replaced -- said, but not put on the Fleet page, since replacing it
 * is what not keeping it means -- and stopping removes it.
 */
static void
test_keep_false_unchanged(
	void
){
	g_autoptr(ClawtPodBridge) bridge = NULL;
	g_autoptr(ClawtComputer) computer = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) seen = g_ptr_array_new_with_free_func(g_free);
	g_autofree gchar *dir = g_dir_make_tmp("clawt-keep-XXXXXX", NULL);
	g_autofree gchar *inspected = NULL;
	Podman *podman = podman_start();
	guint handler;

	podman->exists = TRUE;
	inspected = inspect_json("registry.fedoraproject.org/fedora:44", "", dir,
	                         "/data/source", TRUE);
	podman_cli_says(podman, inspected);

	computer = fresh_keeper(podman, &bridge, dir);
	if (computer == NULL)
		goto out;

	clawt_container_computer_set_keep(CLAWT_CONTAINER_COMPUTER(computer),
	                                  FALSE);

	handler = g_log_set_handler(G_LOG_DOMAIN, G_LOG_LEVEL_MESSAGE,
	                            capture_messages, seen);
	g_assert_true(clawt_computer_start(computer, &error));
	g_log_remove_handler(G_LOG_DOMAIN, handler);
	g_assert_no_error(error);

	g_assert_cmpuint(podman->removes, ==, 1);
	g_assert_cmpuint(podman->creates, ==, 1);
	g_assert_cmpuint(messages_matching(
	                     seen, "recreating clawt-keeper: keep is false*"),
	                 ==, 1);
	g_assert_null(clawt_container_computer_get_last_recreate(
	    CLAWT_CONTAINER_COMPUTER(computer)));

	/* Torn down on stop, as before. */
	g_assert_true(clawt_computer_stop(computer, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(podman->removes, ==, 2);
	g_assert_false(podman->exists);
	g_assert_cmpint(clawt_computer_get_state(computer), ==,
	                CLAWT_COMPUTER_STATE_ABSENT);

out:
	podman_stop(podman);
	clawt_test_remove_tree(dir);
}

/*
 * The collision path no longer destroys a kept container.  podman could
 * not be asked about the name (the inspect fails), then the create finds
 * the name taken: the start fails saying so, and nothing is removed.
 * Once podman answers, the next start adopts the container.
 */
static void
test_name_taken_is_not_destroyed(
	void
){
	g_autoptr(ClawtPodBridge) bridge = NULL;
	g_autoptr(ClawtComputer) computer = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("clawt-keep-XXXXXX", NULL);
	g_autofree gchar *inspected = NULL;
	g_autoptr(GPtrArray) seen = g_ptr_array_new_with_free_func(g_free);
	WarningCapture capture;
	Podman *podman = podman_start();

	podman->exists = TRUE;
	podman->inspect_fails = TRUE;
	inspected = inspect_json("registry.fedoraproject.org/fedora:44", "", dir,
	                         "/data/source", TRUE);
	podman_cli_says(podman, inspected);

	computer = fresh_keeper(podman, &bridge, dir);
	if (computer == NULL)
		goto out;

	start_capturing_warnings(&capture, seen);
	g_assert_false(clawt_computer_start(computer, &error));
	stop_capturing_warnings(&capture);
	g_assert_cmpuint(messages_matching(seen,
	                     "container clawt-keeper: a container named "
	                     "clawt-keeper already exists and could not be "
	                     "adopted, so nothing was removed*"), ==, 1);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION);
	g_assert_nonnull(strstr(error->message, "nothing was removed"));
	g_clear_error(&error);

	g_assert_cmpuint(podman->removes, ==, 0);
	g_assert_cmpuint(podman->creates, ==, 0);
	g_assert_true(podman->exists);

	/* podman answers again: the next start asks, and adopts. */
	podman->inspect_fails = FALSE;
	g_assert_true(clawt_computer_start(computer, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(podman->removes, ==, 0);
	g_assert_cmpuint(podman->creates, ==, 0);
	g_assert_cmpint(clawt_computer_get_state(computer), ==,
	                CLAWT_COMPUTER_STATE_RUNNING);

out:
	podman_stop(podman);
	clawt_test_remove_tree(dir);
}

/*
 * A comparison that cannot be made keeps the container: the cost is a
 * container on an old setting until somebody rebuilds it, and the
 * opposite is the bug.  Said as a warning.
 */
static void
test_unreadable_inspect_keeps(
	void
){
	g_autoptr(ClawtPodBridge) bridge = NULL;
	g_autoptr(ClawtComputer) computer = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("clawt-keep-XXXXXX", NULL);
	g_autofree gchar *fail = NULL;
	g_autoptr(GPtrArray) seen = g_ptr_array_new_with_free_func(g_free);
	WarningCapture capture;
	Podman *podman = podman_start();

	podman->exists = TRUE;
	fail = g_strdup(podman->cli_fail);
	g_assert_true(g_file_set_contents(fail, "", -1, NULL));

	computer = fresh_keeper(podman, &bridge, dir);
	if (computer == NULL)
		goto out;

	start_capturing_warnings(&capture, seen);
	g_assert_true(clawt_computer_start(computer, &error));
	stop_capturing_warnings(&capture);
	g_assert_cmpuint(messages_matching(seen,
	                     "container clawt-keeper: adopted without comparing "
	                     "it with the config*inspect failed*"), ==, 1);
	g_assert_no_error(error);

	g_assert_cmpuint(podman->removes, ==, 0);
	g_assert_cmpuint(podman->creates, ==, 0);

out:
	podman_stop(podman);
	clawt_test_remove_tree(dir);
}

/* No container under the name: one 404, then the ordinary create. */
static void
test_nothing_there_is_created(
	void
){
	g_autoptr(ClawtPodBridge) bridge = NULL;
	g_autoptr(ClawtComputer) computer = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("clawt-keep-XXXXXX", NULL);
	Podman *podman = podman_start();

	computer = fresh_keeper(podman, &bridge, dir);
	if (computer == NULL)
		goto out;

	g_assert_true(clawt_computer_start(computer, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(podman->creates, ==, 1);
	g_assert_cmpuint(podman->removes, ==, 0);
	g_assert_cmpuint(podman->inspects, ==, 1);
	g_assert_null(clawt_container_computer_get_last_recreate(
	    CLAWT_CONTAINER_COMPUTER(computer)));

out:
	podman_stop(podman);
	clawt_test_remove_tree(dir);
}

/* ── A quiet exec (podomation 1.1.4, VENTURE #764) ──────────────────── */

/*
 * A command quiet for longer than the container module's request
 * timeout, and well inside its own deadline, still runs to its answer.
 *
 * podomation 1.1.4 fails a read that sees nothing for request_timeout
 * (60 s by default), so a quiet build given ten minutes was cut off at
 * one with "may still be running".  The fake's exec is quiet for 2.5 s
 * against a bound of 1 s, which the bridge is told so that the test runs
 * in seconds: with the exec's own 10 s deadline passed down it answers;
 * with the module's bound left as it was it fails.
 *
 * Then the same quiet exec through a plain bounded call -- not an exec --
 * fails at the 1 s bound: so the fake really is quiet enough to trip it,
 * and the raise did not outlive the exec that asked for it.
 */
static void
test_quiet_exec_within_deadline(
	void
){
	g_autoptr(ClawtPodBridge) bridge = NULL;
	g_autoptr(ClawtComputer) computer = NULL;
	g_autoptr(ClawtExecResult) result = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GHashTable) answer = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *argv[] = { "make", "check", NULL };
	Podman *podman = podman_start();

	podman->exists = TRUE;
	podman->exec_quiet_ms = 2500;

	computer = fresh_keeper(podman, &bridge, NULL);
	if (computer == NULL)
		goto out;

	clawt_pod_bridge_set_request_timeout(bridge, 1);
	g_assert_cmpuint(clawt_pod_bridge_get_request_timeout(bridge), ==, 1);

	/* The container computer's exec: its deadline reaches the module. */
	result = clawt_computer_exec(computer, argv, NULL, 10, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_assert_cmpint(clawt_exec_result_get_exit_status(result), ==, 0);
	g_assert_nonnull(strstr(clawt_exec_result_get_stdout(result), "done"));

	/* And afterwards the bound is the bridge's again. */
	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("target"), g_strdup("keeper"));
	g_hash_table_insert(params, g_strdup("command"), g_strdup("make check"));
	answer = clawt_pod_bridge_call_bounded(bridge, "container", podman->uri,
	                                       "exec", params, 10, &error);
	g_assert_null(answer);
	g_assert_nonnull(error);
	g_assert_nonnull(strstr(error->message, "may still be running"));

	g_mutex_lock(&podman->lock);
	g_assert_cmpuint(podman->execs, ==, 2);
	g_mutex_unlock(&podman->lock);

out:
	podman_stop(podman);
}

/* ── podman's init as PID 1 (VENTURE #20) ──────────────────────────── */

/*
 * @json, a container as inspect_json() prints it, with a HostConfig.
 *
 * @init is HostConfig.Init's JSON: "true" for a container made with
 * podman's init, or anything else written there.  "" is the HostConfig
 * podman really prints for a container made *without* one: no Init member
 * at all, since libpod declares it `json:"Init,omitempty"` and omits it
 * when false.  NULL leaves HostConfig out altogether.
 */
static gchar *
with_init(
	const gchar *json,
	const gchar *init
){
	g_auto(GStrv) halves = NULL;
	g_autofree gchar *member = NULL;

	if (init == NULL)
		return g_strdup(json);

	halves = g_strsplit(json, "\"State\":", 2);
	g_assert_cmpuint(g_strv_length(halves), ==, 2);
	member = (*init == '\0')
	         ? g_strdup("\"HostConfig\":{\"NetworkMode\":\"none\"},\"State\":")
	         : g_strdup_printf("\"HostConfig\":{\"NetworkMode\":\"none\","
	                           "\"Init\":%s},\"State\":", init);

	return g_strconcat(halves[0], member, halves[1], NULL);
}

/* A container agent's computer, built by the factory from @yaml's alpha. */
static ClawtComputer *
factory_container(
	ClawtPodBridge *bridge,
	const gchar    *yaml
){
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtConfig) config = clawt_config_load_from_string(yaml, &error);
	ClawtComputer *computer;

	g_assert_no_error(error);
	computer = clawt_computer_factory_create(clawt_config_get_agent(config, "alpha"),
	                                         NULL, bridge, &error);
	g_assert_no_error(error);
	g_assert_nonnull(computer);
	g_assert_true(CLAWT_IS_CONTAINER_COMPUTER(computer));

	return computer;
}

/*
 * The create request says init, both ways: true with the key unset --
 * the default -- and false when the config turns it off.  Asserted on
 * the parameters podomation is handed, since what a module older than
 * podomation v1.0.5 does with them (it ignores the key) is not ours.
 */
static void
test_init_in_create_params(
	void
){
	g_autoptr(ClawtPodBridge) bridge = clawt_pod_bridge_new(NULL);
	g_autoptr(ClawtComputer) by_default = NULL;
	g_autoptr(ClawtComputer) turned_off = NULL;
	g_autoptr(ClawtComputer) bare = NULL;
	g_autoptr(GHashTable) params = NULL;

	by_default = factory_container(bridge,
		"agents:\n"
		"  - id: alpha\n"
		"    computer:\n"
		"      type: container\n");
	g_assert_true(clawt_container_computer_get_init(
		CLAWT_CONTAINER_COMPUTER(by_default)));
	params = clawt_container_computer_build_create_params(
		CLAWT_CONTAINER_COMPUTER(by_default));
	g_assert_cmpstr(g_hash_table_lookup(params, "init"), ==, "true");
	g_clear_pointer(&params, g_hash_table_unref);

	turned_off = factory_container(bridge,
		"agents:\n"
		"  - id: alpha\n"
		"    computer:\n"
		"      type: container\n"
		"      container:\n"
		"        init: false\n");
	g_assert_false(clawt_container_computer_get_init(
		CLAWT_CONTAINER_COMPUTER(turned_off)));
	params = clawt_container_computer_build_create_params(
		CLAWT_CONTAINER_COMPUTER(turned_off));
	g_assert_cmpstr(g_hash_table_lookup(params, "init"), ==, "false");
	g_clear_pointer(&params, g_hash_table_unref);

	/*
	 * An object nobody configured -- the broker's -- is off: its images
	 * run their own entrypoints, and the key is an agent's.
	 */
	bare = clawt_container_computer_new("keeper", bridge, "example:1");
	params = clawt_container_computer_build_create_params(
		CLAWT_CONTAINER_COMPUTER(bare));
	g_assert_cmpstr(g_hash_table_lookup(params, "init"), ==, "false");
}

/*
 * HostConfig.Init against the wanted setting: a difference either way
 * is a recreate, saying which way; the same is not.  A HostConfig with no
 * Init is podman's spelling of false (the upgrade case: every container
 * made before the setting); no HostConfig, or an Init that is not a
 * boolean, cannot be compared and is not a reason.
 */
static void
test_compare_init(
	void
){
	g_autoptr(ClawtPodBridge) bridge = clawt_pod_bridge_new(NULL);
	g_autoptr(ClawtComputer) computer = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("clawt-keep-XXXXXX", NULL);
	g_autofree gchar *base = NULL;
	g_autofree gchar *reason = NULL;
	struct {
		gboolean     wanted;
		const gchar *have;
		const gchar *reason;
	} cases[] = {
		{ TRUE,  "",      "init changed (now on)" },   /* podman's real "off" */
		{ TRUE,  "true",  NULL },
		{ FALSE, "",      NULL },
		{ FALSE, "true",  "init changed (now off)" },
		{ TRUE,  "false", "init changed (now on)" },   /* said outright */
		{ FALSE, "false", NULL },
		{ TRUE,  NULL,    NULL },      /* no HostConfig: cannot tell */
		{ FALSE, NULL,    NULL },
		{ TRUE,  "null",  NULL },      /* not a boolean: cannot tell */
	};
	gsize i;

	computer = keeper_new(bridge, dir);
	base = inspect_json("registry.fedoraproject.org/fedora:44", "", dir,
	                    "/data/source", TRUE);

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *inspected = with_init(base, cases[i].have);

		clawt_container_computer_set_init(CLAWT_CONTAINER_COMPUTER(computer),
		                                  cases[i].wanted);
		reason = reason_for(computer, inspected);
		g_assert_cmpstr(reason, ==, cases[i].reason);
		g_clear_pointer(&reason, g_free);
	}

	clawt_test_remove_tree(dir);
}

/*
 * The upgrade: a kept container made without the init -- inspected as
 * podman prints it, a HostConfig with no Init -- adopted by a daemon that
 * wants it.  Exactly one remove and one create, the reason logged and kept
 * for the Fleet page -- and a container that already has it is kept.
 */
static void
test_recreate_when_init_changed(
	void
){
	const gchar *have[] = { "", "true" };
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(have); i++) {
		g_autoptr(ClawtPodBridge) bridge = NULL;
		g_autoptr(ClawtComputer) computer = NULL;
		g_autoptr(GError) error = NULL;
		g_autoptr(GPtrArray) seen = g_ptr_array_new_with_free_func(g_free);
		g_autofree gchar *dir = g_dir_make_tmp("clawt-keep-XXXXXX", NULL);
		g_autofree gchar *base = NULL;
		g_autofree gchar *inspected = NULL;
		gboolean upgrade = (*have[i] == '\0');
		Podman *podman = podman_start();
		guint handler;

		podman->exists = TRUE;
		base = inspect_json("registry.fedoraproject.org/fedora:44", "", dir,
		                    "/data/source", TRUE);
		inspected = with_init(base, have[i]);
		podman_cli_says(podman, inspected);

		computer = fresh_keeper(podman, &bridge, dir);
		if (computer == NULL) {
			podman_stop(podman);
			clawt_test_remove_tree(dir);
			return;
		}
		clawt_container_computer_set_init(CLAWT_CONTAINER_COMPUTER(computer), TRUE);

		handler = g_log_set_handler(G_LOG_DOMAIN, G_LOG_LEVEL_MESSAGE,
		                            capture_messages, seen);
		g_assert_true(clawt_computer_start(computer, &error));
		g_log_remove_handler(G_LOG_DOMAIN, handler);
		g_assert_no_error(error);

		g_assert_cmpuint(podman->removes, ==, upgrade ? 1 : 0);
		g_assert_cmpuint(podman->creates, ==, upgrade ? 1 : 0);
		g_assert_cmpint(clawt_computer_get_state(computer), ==,
		                CLAWT_COMPUTER_STATE_RUNNING);

		if (upgrade) {
			g_assert_cmpuint(messages_matching(
			                     seen, "recreating clawt-keeper: init changed "
			                           "(now on)"), ==, 1);
			g_assert_true(g_pattern_match_simple(
				"recreated clawt-keeper at *: init changed (now on)",
				clawt_container_computer_get_last_recreate(
					CLAWT_CONTAINER_COMPUTER(computer))));
		} else {
			g_assert_cmpuint(messages_matching(seen, "recreating *"), ==, 0);
			g_assert_cmpuint(messages_matching(seen, "*adopted the existing*"),
			                 ==, 1);
			g_assert_null(clawt_container_computer_get_last_recreate(
				CLAWT_CONTAINER_COMPUTER(computer)));
		}

		podman_stop(podman);
		clawt_test_remove_tree(dir);
	}
}

/* What a label says its level is. */
static void
test_level_of_label(
	void
){
	gchar *level;

	level = clawt_selinux_level_of_label(
		"system_u:system_r:container_t:s0:c100,c200");
	g_assert_cmpstr(level, ==, "s0:c100,c200");
	g_free(level);

	level = clawt_selinux_level_of_label("system_u:system_r:container_t:s0:c5");
	g_assert_cmpstr(level, ==, "s0:c5");
	g_free(level);

	g_assert_null(clawt_selinux_level_of_label(NULL));
	g_assert_null(clawt_selinux_level_of_label(""));
	g_assert_null(clawt_selinux_level_of_label(
		"system_u:system_r:spc_t:s0-s0:c0.c1023"));
	g_assert_null(clawt_selinux_level_of_label("unconfined_t"));
}

/*
 * VENTURE #430: /tmp is a host directory clawtilla owns, bound rw with
 * the shared relabel at create -- and only at create.  A container made
 * before it (no /tmp bind) is not a reason to recreate, nor is one that
 * has it; it arrives at the next rebuild.  A /tmp the agent declared
 * wins.
 */
static void
test_tmp_mount_at_create_only(
	void
){
	g_autoptr(ClawtPodBridge) bridge = clawt_pod_bridge_new(NULL);
	g_autoptr(ClawtComputer) computer = NULL;
	g_autoptr(ClawtComputer) declared = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(ClawtMount) own = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("clawt-keep-XXXXXX", NULL);
	g_autofree gchar *tmp = g_build_filename(dir, "tmp", NULL);
	g_autofree gchar *inspected = NULL;
	g_autofree gchar *reason = NULL;
	const gchar *image = "registry.fedoraproject.org/fedora:44";
	const gchar *mounts;

	computer = keeper_new(bridge, dir);
	clawt_container_computer_set_tmp_dir(CLAWT_CONTAINER_COMPUTER(computer),
	                                     tmp);
	params = clawt_container_computer_build_create_params(
		CLAWT_CONTAINER_COMPUTER(computer));
	mounts = g_hash_table_lookup(params, "mounts");
	g_assert_nonnull(strstr(mounts, "\"destination\":\"/tmp\""));
	g_assert_nonnull(strstr(mounts, tmp));
	g_assert_nonnull(strstr(mounts, "\"relabel\":\"shared\""));
	g_assert_false(g_file_test(tmp, G_FILE_TEST_EXISTS));
	g_clear_pointer(&params, g_hash_table_unref);

	/* made before the mount existed: kept, not recreated */
	inspected = inspect_json(image, "", dir, "/data/source", TRUE);
	reason = reason_for(computer, inspected);
	g_assert_null(reason);
	g_clear_pointer(&inspected, g_free);

	/* made with it: kept too */
	inspected = g_strdup_printf(
		"[{\"ImageName\":\"%s\",\"Mounts\":["
		"{\"Type\":\"bind\",\"Source\":\"%s\",\"Destination\":\"/data/source\","
		"\"RW\":true},"
		"{\"Type\":\"bind\",\"Source\":\"%s\",\"Destination\":\"/tmp\","
		"\"RW\":true}]}]", image, dir, tmp);
	reason = reason_for(computer, inspected);
	g_assert_null(reason);

	/* the agent's own /tmp wins */
	declared = keeper_new(bridge, NULL);
	own = rw_mount(dir, "/tmp");
	clawt_computer_add_mount(declared, own);
	clawt_container_computer_set_tmp_dir(CLAWT_CONTAINER_COMPUTER(declared),
	                                     tmp);
	params = clawt_container_computer_build_create_params(
		CLAWT_CONTAINER_COMPUTER(declared));
	g_assert_null(strstr(g_hash_table_lookup(params, "mounts"), tmp));

	clawt_test_remove_tree(dir);
}

/*
 * computer.agent_socket: read adds two read-only binds of clawtilla's own,
 * is a reason to make a kept container again both ways, and is told to the
 * agent.  Its host side is made before podman is asked for anything.
 */
static void
test_socket_dir_is_a_mount(
	void
){
	g_autoptr(ClawtPodBridge) bridge = NULL;
	g_autoptr(ClawtComputer) computer = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("clawt-keep-XXXXXX", NULL);
	g_autofree gchar *held = g_build_filename(dir, "sockets", "keeper",
	                                          NULL);
	g_autofree gchar *client = g_build_filename(held, "clawtilla", NULL);
	g_autofree gchar *without = NULL;
	g_autofree gchar *with = NULL;
	g_autofree gchar *reason = NULL;
	g_autofree gchar *silent = NULL;
	g_autofree gchar *told = NULL;
	const gchar *image = "registry.fedoraproject.org/fedora:44";
	const gchar *mounts;
	Podman *podman = podman_start();
	ClawtContainerComputer *box;
	struct stat st;

	computer = fresh_keeper(podman, &bridge, dir);
	if (computer == NULL)
		goto out;
	box = CLAWT_CONTAINER_COMPUTER(computer);

	without = inspect_json(image, "", dir, "/data/source", TRUE);
	with = g_strdup_printf(
		"[{\"ImageName\":\"%s\",\"Mounts\":["
		"{\"Type\":\"bind\",\"Source\":\"%s\",\"Destination\":\"/data/source\","
		"\"RW\":true},"
		"{\"Type\":\"bind\",\"Source\":\"%s\",\"Destination\":\"/run/clawtilla\","
		"\"RW\":false},"
		"{\"Type\":\"bind\",\"Source\":\"%s\","
		"\"Destination\":\"/usr/local/bin/clawtilla\",\"RW\":false}]}]",
		image, dir, held, client);

	/* Off: nothing in the request, and one that has it is made again. */
	params = clawt_container_computer_build_create_params(box);
	g_assert_null(strstr(g_hash_table_lookup(params, "mounts"),
	                     "/run/clawtilla"));
	g_clear_pointer(&params, g_hash_table_unref);
	silent = clawt_computer_describe(computer);
	g_assert_null(strstr(silent, "/usr/local/bin/clawtilla"));
	reason = reason_for(computer, without);
	g_assert_null(reason);
	reason = reason_for(computer, with);
	g_assert_nonnull(strstr(reason, "-/run/clawtilla"));
	g_clear_pointer(&reason, g_free);

	/* On. */
	clawt_container_computer_set_socket_dir(box, held);
	params = clawt_container_computer_build_create_params(box);
	mounts = g_hash_table_lookup(params, "mounts");
	g_assert_nonnull(strstr(mounts, "\"destination\":\"/run/clawtilla\""));
	g_assert_nonnull(strstr(mounts,
	                        "\"destination\":\"/usr/local/bin/clawtilla\""));
	told = clawt_computer_describe(computer);
	g_assert_nonnull(strstr(told, "/usr/local/bin/clawtilla"));
	reason = reason_for(computer, without);
	g_assert_nonnull(strstr(reason, "+/run/clawtilla"));
	g_clear_pointer(&reason, g_free);
	reason = reason_for(computer, with);
	g_assert_null(reason);

	g_assert_true(clawt_computer_start(computer, &error));
	g_assert_no_error(error);
	g_assert_cmpint(stat(client, &st), ==, 0);
	g_assert_cmpuint(st.st_mode & 0777, ==, 0755);
	g_assert_cmpint(stat(held, &st), ==, 0);
	g_assert_cmpuint(st.st_mode & 0777, ==, 0700);

	/* The runtime directory is empty after a reboot: put back at a start. */
	g_assert_true(clawt_computer_stop(computer, &error));
	g_assert_cmpint(g_unlink(client), ==, 0);
	g_assert_cmpint(g_rmdir(held), ==, 0);
	g_assert_true(clawt_computer_start(computer, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_test(client, G_FILE_TEST_IS_EXECUTABLE));

out:
	podman_stop(podman);
	clawt_test_remove_tree(dir);
}

/*
 * The host side of /tmp is in the workspace, which the container writes.
 * A link there is not made into the container's /tmp, neither when the
 * container is made nor when it is started again.
 */
static void
test_tmp_is_not_a_link(
	void
){
	g_autoptr(ClawtPodBridge) bridge = NULL;
	g_autoptr(ClawtComputer) computer = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("clawt-keep-XXXXXX", NULL);
	g_autofree gchar *workspace = g_build_filename(dir, "workspace", NULL);
	g_autofree gchar *mine = g_build_filename(dir, "mine", NULL);
	g_autofree gchar *tmp = g_build_filename(workspace, "tmp", NULL);
	Podman *podman = podman_start();
	struct stat st;

	g_assert_cmpint(g_mkdir(workspace, 0700), ==, 0);
	g_assert_cmpint(g_mkdir(mine, 0700), ==, 0);
	g_assert_cmpint(symlink(mine, tmp), ==, 0);

	computer = fresh_keeper(podman, &bridge, dir);
	if (computer == NULL)
		goto out;
	clawt_container_computer_set_tmp_dir(CLAWT_CONTAINER_COMPUTER(computer),
	                                     tmp);

	g_assert_false(clawt_computer_start(computer, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION);
	g_assert_nonnull(strstr(error->message, tmp));
	g_clear_error(&error);
	g_assert_cmpuint(podman->creates, ==, 0);
	g_assert_cmpint(stat(mine, &st), ==, 0);
	g_assert_cmpuint(st.st_mode & 07777, ==, 0700);

	/* The remedy the refusal names. */
	g_assert_cmpint(g_unlink(tmp), ==, 0);
	g_assert_true(clawt_computer_start(computer, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(podman->creates, ==, 1);
	g_assert_cmpint(lstat(tmp, &st), ==, 0);
	g_assert_true(S_ISDIR(st.st_mode));
	g_assert_cmpuint(st.st_mode & 07777, ==, 01777);

	/* Put there while it was stopped. */
	g_assert_true(clawt_computer_stop(computer, &error));
	g_assert_cmpint(g_rmdir(tmp), ==, 0);
	g_assert_cmpint(symlink(mine, tmp), ==, 0);
	g_assert_false(clawt_computer_start(computer, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION);
	g_assert_cmpint(stat(mine, &st), ==, 0);
	g_assert_cmpuint(st.st_mode & 07777, ==, 0700);

out:
	podman_stop(podman);
	clawt_test_remove_tree(dir);
}

/*
 * A remove podman refuses is a failed teardown: the container is still
 * there, so the object still knows it.  One that is already gone is torn
 * down.
 */
static void
test_teardown_refused_keeps_the_container(
	void
){
	g_autoptr(ClawtPodBridge) bridge = NULL;
	g_autoptr(ClawtComputer) computer = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("clawt-keep-XXXXXX", NULL);
	Podman *podman = podman_start();

	computer = fresh_keeper(podman, &bridge, dir);
	if (computer == NULL)
		goto out;

	g_assert_true(clawt_computer_start(computer, &error));
	g_assert_no_error(error);

	podman->remove_fails = TRUE;
	g_assert_false(clawt_computer_teardown(computer, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION);
	g_clear_error(&error);
	g_assert_true(podman->exists);
	g_assert_cmpint(clawt_computer_get_state(computer), ==,
	                CLAWT_COMPUTER_STATE_ERROR);
	g_assert_cmpstr(clawt_container_computer_get_container_id(
	                    CLAWT_CONTAINER_COMPUTER(computer)), ==, "fresh0001");

	podman->remove_fails = FALSE;
	podman->exists = FALSE;
	g_assert_true(clawt_computer_teardown(computer, &error));
	g_assert_no_error(error);
	g_assert_cmpint(clawt_computer_get_state(computer), ==,
	                CLAWT_COMPUTER_STATE_ABSENT);

out:
	podman_stop(podman);
	clawt_test_remove_tree(dir);
}

/* ── The daemon's own verbs ────────────────────────────────────────── */

typedef struct {
	gchar        *dir;
	gchar        *socket;
	GMainContext *context;
	ClawtDaemon  *daemon;
	ClawtClient  *client;
	Podman       *podman;
} Fleet;

/*
 * A daemon on the fake podman with `keeper` and `lazy`, whose containers
 * are their own (`lazy`'s starts with its first command, not with it),
 * and `one` and `two` on the shared machine `box`.  FALSE with the test
 * skipped when the container module has not been built.
 */
static gboolean
fleet_setup(
	Fleet *fleet
){
	g_autoptr(ClawtPodBridge) probe =
		clawt_pod_bridge_new(CLAWT_TEST_POD_MODULE_DIR);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;

	fleet->podman = podman_start();
	if (!clawt_pod_bridge_load_module_for(probe, "container",
	                                      fleet->podman->uri, NULL)) {
		g_test_skip("podomation's container module has not been built");
		podman_stop(fleet->podman);
		return FALSE;
	}

	fleet->dir = g_dir_make_tmp("clawt-keep-fleet-XXXXXX", NULL);
	fleet->socket = g_build_filename(fleet->dir, "d.sock", NULL);
	path = g_build_filename(fleet->dir, "config.yaml", NULL);
	yaml = g_strdup_printf(
		"daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
		"  socket: \"%s\"\n  automation_dir: \"%s/pods\"\n"
		"  pod_module_dir: \"%s\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"  exchange_dir: \"%s/exchange\"\n"
		"computers:\n  - id: box\n    type: container\n"
		"    container:\n      image: fedora:44\n      connection: \"%s\"\n"
		"agents:\n"
		"  - id: keeper\n    runtime:\n      autostart: false\n"
		"    computer:\n      type: container\n"
		"      container:\n        image: fedora:44\n"
		"        connection: \"%s\"\n"
		"  - id: lazy\n    runtime:\n      autostart: false\n"
		"    computer:\n      type: container\n      start: on_first_use\n"
		"      container:\n        image: fedora:44\n"
		"        connection: \"%s\"\n"
		"  - id: one\n    runtime:\n      autostart: false\n"
		"    computer:\n      use: box\n"
		"  - id: two\n    runtime:\n      autostart: false\n"
		"    computer:\n      use: box\n",
		fleet->dir, fleet->socket, fleet->dir, CLAWT_TEST_POD_MODULE_DIR,
		fleet->dir, fleet->dir, fleet->podman->uri, fleet->podman->uri,
		fleet->podman->uri);
	g_assert_true(g_file_set_contents(path, yaml, -1, &error));
	g_assert_no_error(error);

	/* The client's own too: its hello is answered from inside connect(). */
	fleet->context = g_main_context_ref(g_main_context_default());
	fleet->daemon = clawt_daemon_new(path, fleet->context);
	g_assert_true(clawt_daemon_start(fleet->daemon, &error));
	g_assert_no_error(error);
	/* A machine's mounts are in its agent's workspace: made by now. */
	clawt_daemon_render_flush(fleet->daemon);
	fleet->client = clawt_client_new(fleet->socket);
	g_assert_true(clawt_client_connect(fleet->client, &error));
	g_assert_no_error(error);

	return TRUE;
}

static void
fleet_teardown(
	Fleet *fleet
){
	clawt_client_disconnect(fleet->client);
	g_clear_object(&fleet->client);
	clawt_daemon_stop(fleet->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fleet->daemon);
	while (g_main_context_iteration(fleet->context, FALSE))
		;
	g_clear_pointer(&fleet->context, g_main_context_unref);
	podman_stop(fleet->podman);
	clawt_test_remove_tree(fleet->dir);
	g_free(fleet->dir);
	g_free(fleet->socket);
}

static JsonNode *
agent_payload(
	const gchar *agent
){
	g_autoptr(JsonBuilder) builder = json_builder_new();

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "agent");
	json_builder_add_string_value(builder, agent);
	json_builder_end_object(builder);

	return json_builder_get_root(builder);
}

typedef struct {
	gboolean  done;
	JsonNode *reply;
	GError   *error;
} Answer;

static void
on_answer(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Answer *answer = user_data;

	answer->reply = clawt_client_request_finish(CLAWT_CLIENT(source), result,
	                                            &answer->error);
	answer->done = TRUE;
}

static gboolean
on_tick(
	gpointer user_data
){
	(*(guint *)user_data)++;

	return G_SOURCE_CONTINUE;
}

static void
fleet_wait(
	Fleet    *fleet,
	gboolean *done
){
	gint64 deadline = g_get_monotonic_time() + 60 * G_USEC_PER_SEC;

	while (!*done) {
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		if (!g_main_context_iteration(fleet->context, FALSE))
			g_usleep(1000);
	}
}

/* The verb over the fleet's own socket; the refusal's text, or NULL for a yes. */
static gchar *
fleet_ask(
	Fleet       *fleet,
	const gchar *kind,
	const gchar *agent
){
	Answer answer = { 0 };
	gchar *refused = NULL;

	clawt_client_request_async(fleet->client, kind, agent_payload(agent),
	                           NULL, on_answer, &answer);
	fleet_wait(fleet, &answer.done);
	if (answer.error != NULL)
		refused = g_strdup(answer.error->message);
	g_clear_error(&answer.error);
	g_clear_pointer(&answer.reply, json_node_unref);

	return refused;
}

/*
 * `computer start` on an agent that is stopped and has no computer object
 * builds the machine its own start would: with the exchange (VENTURE
 * #998).  One without it was a different container to the comparison
 * that decides whether a kept one is adopted or replaced.
 */
static void
test_computer_start_mounts_the_exchange(
	void
){
	Fleet fleet = { 0 };
	g_autofree gchar *refused = NULL;

	if (!fleet_setup(&fleet))
		return;

	refused = fleet_ask(&fleet, "computer.start", "keeper");
	g_assert_null(refused);
	g_assert_cmpuint(fleet.podman->creates, ==, 1);
	g_assert_nonnull(strstr(fleet.podman->created, "clawt-keeper"));
	g_assert_nonnull(strstr(fleet.podman->created,
	                        CLAWT_EXCHANGE_MOUNT_POINT));

	fleet_teardown(&fleet);
}

/*
 * On a shared machine the verb acts on that machine, under its name and
 * with everybody's workspace, not on one made up for the agent.
 */
static void
test_computer_start_is_the_shared_machine(
	void
){
	Fleet fleet = { 0 };
	g_autofree gchar *refused = NULL;
	g_autofree gchar *other = clawt_computer_shared_workspace_path("two");

	if (!fleet_setup(&fleet))
		return;

	refused = fleet_ask(&fleet, "computer.start", "one");
	g_assert_null(refused);
	g_assert_cmpuint(fleet.podman->creates, ==, 1);
	g_assert_nonnull(strstr(fleet.podman->created, "clawt-c.box"));
	g_assert_null(strstr(fleet.podman->created, "clawt-one"));
	g_assert_nonnull(strstr(fleet.podman->created, other));

	fleet_teardown(&fleet);
}

/*
 * A rebuild answers when it is done and the daemon keeps serving
 * meanwhile: an unrelated timer on its context goes on firing while the
 * create is held, and the machine being rebuilt is refused to everybody
 * else until then.
 */
static void
test_rebuild_leaves_the_loop_running(
	void
){
	Fleet fleet = { 0 };
	g_autofree gchar *during = NULL;
	g_autofree gchar *after = NULL;
	Answer answer = { 0 };
	Answer second = { 0 };
	GSource *tick;
	gint64 until;
	guint ticks = 0;

	if (!fleet_setup(&fleet))
		return;

	g_atomic_int_set(&fleet.podman->create_held, 1);

	tick = g_timeout_source_new(100);
	g_source_set_callback(tick, on_tick, &ticks, NULL);
	g_source_attach(tick, fleet.context);

	clawt_client_request_async(fleet.client, "computer.rebuild",
	                           agent_payload("keeper"), NULL, on_answer,
	                           &answer);

	/* Into the middle of it: the request read, the create not answered. */
	until = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
	while (fleet.daemon->machines_busy == NULL ||
	       g_hash_table_size(fleet.daemon->machines_busy) == 0) {
		g_assert_cmpint(g_get_monotonic_time(), <, until);
		if (!g_main_context_iteration(fleet.context, FALSE))
			g_usleep(1000);
	}
	g_assert_false(answer.done);

	during = fleet_ask(&fleet, "computer.start", "keeper");
	g_assert_nonnull(during);
	g_assert_nonnull(strstr(during, "being rebuilt"));
	clawt_client_request_async(fleet.client, "computer.rebuild",
	                           agent_payload("keeper"), NULL, on_answer,
	                           &second);
	ticks = 0;

	while (ticks < 8 && !answer.done)
		g_main_context_iteration(fleet.context, TRUE);
	fleet_wait(&fleet, &second.done);
	g_assert_cmpuint(ticks, >=, 8);
	g_assert_false(answer.done);

	g_atomic_int_set(&fleet.podman->create_held, 0);
	fleet_wait(&fleet, &answer.done);
	g_assert_no_error(answer.error);
	g_assert_nonnull(second.error);
	g_assert_nonnull(strstr(second.error->message, "being rebuilt"));
	g_assert_cmpuint(fleet.podman->creates, ==, 1);

	/* Over: the machine is anybody's again, gone from podman or not. */
	fleet.podman->exists = FALSE;
	after = fleet_ask(&fleet, "computer.start", "keeper");
	g_assert_null(after);

	g_source_destroy(tick);
	g_source_unref(tick);
	g_clear_pointer(&answer.reply, json_node_unref);
	g_clear_pointer(&second.reply, json_node_unref);
	g_clear_error(&second.error);
	fleet_teardown(&fleet);
}

/*
 * A start nobody is waiting on -- a message waking an agent stopped for
 * being idle -- is kept while the machine is rebuilt and made afterwards.
 * Refused like a person's, it left the message to an agent nothing would
 * wake again.  A rename is refused meanwhile.
 */
static void
test_a_start_waits_for_the_rebuild(
	void
){
	Fleet fleet = { 0 };
	g_autofree gchar *stub = NULL;
	g_autoptr(JsonBuilder) builder = json_builder_new();
	Answer answer = { 0 };
	Answer renamed = { 0 };
	ClawtAgent *agent;
	gint64 until;

	if (!fleet_setup(&fleet))
		return;

	stub = g_build_filename(fleet.dir, "libreclaw", NULL);
	g_assert_true(g_file_set_contents(stub, "#!/bin/sh\nexec sleep 600\n",
	                                  -1, NULL));
	g_assert_cmpint(g_chmod(stub, 0755), ==, 0);
	clawt_daemon_set_libreclaw_binary(fleet.daemon, stub);

	agent = clawt_agent_manager_get(fleet.daemon->agents, "lazy");
	g_assert_cmpint(clawt_agent_get_state(agent), ==,
	                CLAWT_AGENT_STATE_STOPPED);

	g_atomic_int_set(&fleet.podman->create_held, 1);
	clawt_client_request_async(fleet.client, "computer.rebuild",
	                           agent_payload("lazy"), NULL, on_answer,
	                           &answer);
	until = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
	while (fleet.daemon->machines_busy == NULL ||
	       g_hash_table_size(fleet.daemon->machines_busy) == 0) {
		g_assert_cmpint(g_get_monotonic_time(), <, until);
		if (!g_main_context_iteration(fleet.context, FALSE))
			g_usleep(1000);
	}

	clawt_daemon_start_agent_background(fleet.daemon, "lazy");

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "from");
	json_builder_add_string_value(builder, "lazy");
	json_builder_set_member_name(builder, "to");
	json_builder_add_string_value(builder, "holder");
	json_builder_end_object(builder);
	clawt_client_request_async(fleet.client, "agent.rename",
	                           json_builder_get_root(builder), NULL,
	                           on_answer, &renamed);
	fleet_wait(&fleet, &renamed.done);
	g_assert_nonnull(renamed.error);
	g_assert_nonnull(strstr(renamed.error->message, "being rebuilt"));
	g_assert_false(answer.done);
	g_assert_cmpint(clawt_agent_get_state(agent), ==,
	                CLAWT_AGENT_STATE_STOPPED);

	g_atomic_int_set(&fleet.podman->create_held, 0);
	fleet_wait(&fleet, &answer.done);
	g_assert_no_error(answer.error);

	until = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
	while (clawt_agent_get_state(agent) == CLAWT_AGENT_STATE_STOPPED) {
		g_assert_cmpint(g_get_monotonic_time(), <, until);
		if (!g_main_context_iteration(fleet.context, FALSE))
			g_usleep(1000);
	}
	g_assert_cmpuint(g_hash_table_size(fleet.daemon->starts_waiting), ==, 0);

	clawt_daemon_stop_agent(fleet.daemon, "lazy", FALSE);
	g_clear_pointer(&answer.reply, json_node_unref);
	g_clear_pointer(&renamed.reply, json_node_unref);
	g_clear_error(&renamed.error);
	fleet_teardown(&fleet);
}

/* ── Loading a module once ─────────────────────────────────────────── */

typedef struct {
	ClawtPodBridge *bridge;
	const gchar    *uri;
	gint           *go;
} Loader;

static gpointer
load_together(
	gpointer data
){
	Loader *loader = data;

	while (g_atomic_int_get(loader->go) == 0)
		;

	g_assert_true(clawt_pod_bridge_load_module_for(
		loader->bridge, "container", loader->uri, NULL));

	return NULL;
}

static guint
podman_streams(
	Podman *podman
){
	guint streams;

	g_mutex_lock(&podman->lock);
	streams = podman->streams;
	g_mutex_unlock(&podman->lock);

	return streams;
}

/*
 * Several workers finding the module missing at once load it once.  Each
 * extra load was an event source started, and then replaced in the table
 * while it ran.
 */
static void
test_module_loads_once(
	void
){
	Podman *podman = podman_start();
	gint64 until = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
	guint before;
	guint round;

	{
		g_autoptr(ClawtPodBridge) first =
			clawt_pod_bridge_new(CLAWT_TEST_POD_MODULE_DIR);

		if (!clawt_pod_bridge_load_module_for(first, "container",
		                                      podman->uri, NULL)) {
			g_test_skip("podomation's container module has not been built");
			podman_stop(podman);
			return;
		}

		/*
		 * Its event stream connects when it gets to it.  Later than the
		 * first round began, it was counted as a second load there.
		 */
		while (podman_streams(podman) == 0) {
			g_assert_cmpint(g_get_monotonic_time(), <, until);
			g_usleep(1000);
		}
	}

	for (round = 0; round < 20; round++) {
		g_autoptr(ClawtPodBridge) bridge =
			clawt_pod_bridge_new(CLAWT_TEST_POD_MODULE_DIR);
		Loader loader = { bridge, podman->uri, NULL };
		GThread *threads[4];
		gint go = 0;
		guint i;

		before = podman_streams(podman);

		loader.go = &go;
		for (i = 0; i < G_N_ELEMENTS(threads); i++)
			threads[i] = g_thread_new("loader", load_together, &loader);
		g_atomic_int_set(&go, 1);
		for (i = 0; i < G_N_ELEMENTS(threads); i++)
			g_thread_join(threads[i]);

		/* Its one event stream connects, and no second one does. */
		until = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
		while (podman_streams(podman) == before &&
		       g_get_monotonic_time() < until)
			g_usleep(1000);
		g_usleep(50 * 1000);
		g_assert_cmpuint(podman_streams(podman), ==, before + 1);
	}

	podman_stop(podman);
}

gint
main(
	gint    argc,
	gchar **argv
){
	g_autofree gchar *path = NULL;
	gint status;

	clawt_test_init(&argc, &argv);

	/* Ours first, so the adoption finds the fake and not a real one. */
	cli_dir = g_dir_make_tmp("clawt-keep-cli-XXXXXX", NULL);
	g_assert_nonnull(cli_dir);
	path = g_strdup_printf("%s:%s", cli_dir,
	                       g_getenv("PATH") != NULL ? g_getenv("PATH")
	                                                : "/usr/bin:/bin");
	g_setenv("PATH", path, TRUE);

	g_test_add_func("/container-keep/level-of-label", test_level_of_label);
	g_test_add_func("/container-keep/compare/matching-is-kept",
	                test_compare_matching_is_kept);
	g_test_add_func("/container-keep/compare/image-names",
	                test_compare_image_names);
	g_test_add_func("/container-keep/compare/mounts", test_compare_mounts);
	g_test_add_func("/container-keep/tmp-mount-at-create-only",
	                test_tmp_mount_at_create_only);
	g_test_add_func("/container-keep/socket-dir-is-a-mount",
	                test_socket_dir_is_a_mount);
	g_test_add_func("/container-keep/tmp-is-not-a-link",
	                test_tmp_is_not_a_link);
	g_test_add_func("/container-keep/compare/level-and-command",
	                test_compare_level_and_command);
	g_test_add_func("/container-keep/compare/unreadable",
	                test_compare_unreadable);
	g_test_add_func("/container-keep/adopt-matching-container",
	                test_adopt_matching_container);
	g_test_add_func("/container-keep/recreate-when-mounts-changed",
	                test_recreate_when_mounts_changed);
	g_test_add_func("/container-keep/recreate-when-image-changed",
	                test_recreate_when_image_changed);
	g_test_add_func("/container-keep/keep-false-unchanged",
	                test_keep_false_unchanged);
	g_test_add_func("/container-keep/name-taken-is-not-destroyed",
	                test_name_taken_is_not_destroyed);
	g_test_add_func("/container-keep/unreadable-inspect-keeps",
	                test_unreadable_inspect_keeps);
	g_test_add_func("/container-keep/init/create-params",
	                test_init_in_create_params);
	g_test_add_func("/container-keep/init/compare", test_compare_init);
	g_test_add_func("/container-keep/init/recreate-once",
	                test_recreate_when_init_changed);
	g_test_add_func("/container-keep/nothing-there-is-created",
	                test_nothing_there_is_created);
	g_test_add_func("/container-keep/exec/quiet-within-deadline",
	                test_quiet_exec_within_deadline);
	g_test_add_func("/container-keep/teardown-refused",
	                test_teardown_refused_keeps_the_container);
	g_test_add_func("/container-keep/daemon/start-mounts-the-exchange",
	                test_computer_start_mounts_the_exchange);
	g_test_add_func("/container-keep/daemon/start-is-the-shared-machine",
	                test_computer_start_is_the_shared_machine);
	g_test_add_func("/container-keep/daemon/rebuild-leaves-the-loop",
	                test_rebuild_leaves_the_loop_running);
	g_test_add_func("/container-keep/daemon/start-waits-for-the-rebuild",
	                test_a_start_waits_for_the_rebuild);
	g_test_add_func("/container-keep/module-loads-once",
	                test_module_loads_once);

	status = g_test_run();

	clawt_test_remove_tree(cli_dir);
	g_free(cli_dir);

	return status;
}
