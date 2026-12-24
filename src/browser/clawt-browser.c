/*
 * clawt-browser.c - A real web browser an agent can drive
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A session is Xvfb plus gsurf, started together and stopped together.
 * The header says why; this file is the plumbing:
 *
 * - Xvfb picks its own display with `-displayfd`, so two sessions (or a
 *   session and the person's own Xvfb) never race for :99.
 * - gsurf is given a generated config naming its profile, its cache and
 *   its control socket (`control.name`), and runs with `--no-modules`:
 *   the modal module would take an agent's typed `j` as "scroll down".
 * - Its environment is the shared allowlist plus DISPLAY and GDK_BACKEND,
 *   never the daemon's.  WAYLAND_DISPLAY is named as a socket that does
 *   not exist, because GTK finds `wayland-0` in XDG_RUNTIME_DIR on its own
 *   and a "headless" session would open on the person's screen.
 * - Both children die with the daemon (PR_SET_PDEATHSIG), or a killed
 *   daemon leaves browsers holding profiles the next one wants.  That
 *   signal follows the thread that forked, so the forking is done by one
 *   thread that lasts as long as the process (spawn_lasting()).
 * - For an agent on `runtime.network: gated` gsurf runs in a network
 *   namespace of its own, with clawtilla-relay bridging the agent's egress
 *   gate into it (clawt_browser_gated_argv()).  gsurf's proxy setting is
 *   only how it finds the gate; the namespace is what stops anything that
 *   ignores the setting.
 */

#include "clawtilla.h"
#include "browser/clawt-browser-private.h"

#include <errno.h>
#include <stdio.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

#include <gio/gio.h>
#include <gio/gunixinputstream.h>
#include <gio/gunixsocketaddress.h>


/* A reply bigger than this is refused while it is read, not after. */
#define REPLY_MAX_BYTES     (64 * 1024 * 1024)
#define START_TIMEOUT_MS    (20000)

/* How long a boxed browser has to end before its box is ended round it. */
#define BOX_STOP_WAIT_MS    (3000)

gboolean
clawt_browser_build_available(void)
{
#ifdef CLAWT_HAVE_GSURF
    return TRUE;
#else
    return FALSE;
#endif
}

/* Where clawtillad is, so a gsurf installed beside it is found first. */
static gchar *
executable_dir(void)
{
    g_autofree gchar *exe = g_file_read_link("/proc/self/exe", NULL);

    return exe != NULL ? g_path_get_dirname(exe) : NULL;
}

/*
 * The oldest gsurf whose typing answers only once the page has every key
 * (0.5.14), on top of page.fill_secret and the secret hold (0.5.13) and
 * page.click, page.type, page.key and an inline screenshot (0.5.10).  An
 * older one would answer the fill with "no such method", or take a
 * screenshot of a page a secret was just typed into, or -- 0.5.13 --
 * answer a fill while its keys were still arriving, so that the next
 * fill's field took the rest of the secret.
 */
#define GSURF_MIN_MAJOR (0)
#define GSURF_MIN_MINOR (5)
#define GSURF_MIN_MICRO (14)

/*
 * Whether @path is a gsurf new enough for the tools, from its --version.
 * A gsurf too old has no page.click and no control.name, so it starts,
 * opens a window, and its control socket never appears under the name
 * asked for -- twenty seconds of "did not answer" for a version problem.
 */
static gboolean
gsurf_new_enough(const gchar *path, gchar **out_version)
{
    const gchar *argv[] = { path, "--version", NULL };
    g_autofree gchar *out = NULL;
    gint status = 0;
    guint major = 0;
    guint minor = 0;
    guint micro = 0;

    if (!g_spawn_sync(NULL, (gchar **)argv, NULL, G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL,
                      &out, NULL, &status, NULL) || out == NULL)
        return FALSE;
    if (sscanf(out, "gsurf %u.%u.%u", &major, &minor, &micro) != 3)
        return FALSE;
    if (out_version != NULL)
        *out_version = g_strdup_printf("%u.%u.%u", major, minor, micro);
    if (major != GSURF_MIN_MAJOR)
        return major > GSURF_MIN_MAJOR;
    if (minor != GSURF_MIN_MINOR)
        return minor > GSURF_MIN_MINOR;
    return micro >= GSURF_MIN_MICRO;
}

gchar *
clawt_browser_resolve_gsurf(GError **error)
{
    g_autofree gchar *exe_dir = executable_dir();
    g_autoptr(GPtrArray) candidates = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GPtrArray) tried = g_ptr_array_new_with_free_func(g_free);
    g_autofree gchar *joined = NULL;
    gchar *on_path;
    guint i;

    /*
     * Beside the binary, the install location, the GSURF_DIR build this
     * binary was checked against, then PATH.  The build comes before PATH
     * on purpose: a distribution's gsurf on PATH is whatever version the
     * image happened to ship, while GSURF_DIR is the one `make GSURF=1`
     * refused to accept until it was new enough.
     */
    if (exe_dir != NULL)
        g_ptr_array_add(candidates, g_build_filename(exe_dir, "gsurf", NULL));
    g_ptr_array_add(candidates, g_build_filename(CLAWT_DATA_DIR, "..", "..", "bin",
                                                 "gsurf", NULL));
#ifdef CLAWT_GSURF_BUILD_BIN
    g_ptr_array_add(candidates, g_strdup(CLAWT_GSURF_BUILD_BIN));
#endif
    on_path = g_find_program_in_path("gsurf");
    if (on_path != NULL)
        g_ptr_array_add(candidates, on_path);

    for (i = 0; i < candidates->len; i++) {
        const gchar *path = g_ptr_array_index(candidates, i);
        g_autofree gchar *version = NULL;

        if (!g_file_test(path, G_FILE_TEST_IS_EXECUTABLE)) {
            g_ptr_array_add(tried, g_strdup(path));
            continue;
        }
        if (gsurf_new_enough(path, &version))
            return g_strdup(path);
        g_ptr_array_add(tried, g_strdup_printf("%s (%s, too old)", path,
                                               version != NULL ? version : "no version"));
    }
    if (on_path == NULL)
        g_ptr_array_add(tried, g_strdup("PATH"));

    g_ptr_array_add(tried, NULL);
    joined = g_strjoinv(", ", (gchar **)tried->pdata);
    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                "no gsurf %d.%d.%d or newer was found (looked at %s); build "
                "one with `make GSURF=1`, which builds GSURF_DIR, or install it",
                GSURF_MIN_MAJOR, GSURF_MIN_MINOR, GSURF_MIN_MICRO, joined);
    return NULL;
}

/* /usr/bin first: another package manager's Xvfb ahead of it on PATH is a
 * different server with different defaults, found by accident. */
static gchar *
resolve_xvfb(GError **error)
{
    gchar *found;

    if (g_file_test("/usr/bin/Xvfb", G_FILE_TEST_IS_EXECUTABLE))
        return g_strdup("/usr/bin/Xvfb");
    found = g_find_program_in_path("Xvfb");
    if (found != NULL)
        return found;

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                "Xvfb was not found (looked in /usr/bin and PATH); a browser "
                "session needs it -- the Fedora package is xorg-x11-server-Xvfb");
    return NULL;
}

/*
 * Every child is forked by the display layer's long-lived spawner
 * (clawt_display_spawn_lasting()), so it dies with the daemon: the death
 * signal follows the forking thread, and a browser tool call's thread
 * ends with the call.
 */
#define spawn_lasting(launcher, argv, error) \
    clawt_display_spawn_lasting((launcher), (argv), (error))
#define child_alive(child) clawt_display_child_alive(child)
#define end_child(child) clawt_display_end_child(child)

/* ── The session ──────────────────────────────────────────────────── */

struct _ClawtBrowser {
    GObject       parent_instance;

    gchar        *id;
    gchar        *dir;
    gchar        *control_name;

    /*
     * How the next start reaches the network, guarded by state: the
     * egress gate's socket, or why there is none for a browser that
     * needs one.  Both NULL is the machine's own network.  `running_gate`
     * is what the browser running now was started with.
     */
    gchar        *gate_socket;
    gchar        *gate_refusal;
    gchar        *running_gate;
    gchar        *run_dir;      /* a gated browser's XDG_RUNTIME_DIR */

    /* Stand-ins for a test (clawt-browser-private.h), NULL otherwise. */
    gchar        *test_xvfb;
    gchar        *test_gsurf;
    gchar        *test_relay;
    gchar        *test_x11_dir;

    /* What the next start uses.  Guarded by lock. */
    gchar        *home;
    gint          width;
    gint          height;
    gint          idle_minutes;

    GMutex        lock;         /* one caller at a time talks to the browser */
    GMutex        state;        /* the fields below, never held across a call */

    GSubprocess  *xvfb;
    GSubprocess  *gsurf;
    gchar        *socket_path;

    gchar        *uri;
    gchar        *title;
    gint64        last_used;
    gchar        *driver;
    gint64        driver_seen;

    /*
     * A secret was typed into the page and it has not been seen to
     * navigate away since.  Set before the fill is sent (fail closed),
     * cleared only when gsurf says its own hold is gone or the session
     * stops.  The last fill is kept for the clients to show: the entry's
     * name and host, never what was typed.
     */
    gboolean      secret_hold;
    gchar        *fill_name;
    gchar        *fill_host;
    gint64        fill_at;

    ClawtBrowserTransport transport;
    gpointer       transport_data;
    GDestroyNotify transport_destroy;

    gint64        next_id;
};

G_DEFINE_FINAL_TYPE(ClawtBrowser, clawt_browser, G_TYPE_OBJECT)

static void stop_locked(ClawtBrowser *self);

static void
clawt_browser_finalize(GObject *object)
{
    ClawtBrowser *self = CLAWT_BROWSER(object);

    g_mutex_lock(&self->lock);
    stop_locked(self);
    g_mutex_unlock(&self->lock);

    if (self->transport_destroy != NULL)
        self->transport_destroy(self->transport_data);

    g_free(self->id);
    g_free(self->dir);
    g_free(self->control_name);
    g_free(self->home);
    g_free(self->socket_path);
    g_free(self->uri);
    g_free(self->title);
    g_free(self->driver);
    g_free(self->fill_name);
    g_free(self->fill_host);
    g_free(self->gate_socket);
    g_free(self->gate_refusal);
    g_free(self->running_gate);
    g_free(self->run_dir);
    g_free(self->test_xvfb);
    g_free(self->test_gsurf);
    g_free(self->test_relay);
    g_free(self->test_x11_dir);
    g_mutex_clear(&self->lock);
    g_mutex_clear(&self->state);

    G_OBJECT_CLASS(clawt_browser_parent_class)->finalize(object);
}

static void
clawt_browser_class_init(ClawtBrowserClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = clawt_browser_finalize;
}

static void
clawt_browser_init(ClawtBrowser *self)
{
    g_mutex_init(&self->lock);
    g_mutex_init(&self->state);
    self->home = g_strdup("about:blank");
    self->width = 1280;
    self->height = 800;
    self->idle_minutes = 15;
}

ClawtBrowser *
clawt_browser_new(const gchar *id, const gchar *dir)
{
    ClawtBrowser *self;
    g_autofree gchar *hash = NULL;

    g_return_val_if_fail(id != NULL, NULL);
    g_return_val_if_fail(dir != NULL, NULL);

    self = g_object_new(CLAWT_TYPE_BROWSER, NULL);
    self->id = g_strdup(id);
    self->dir = g_strdup(dir);

    /*
     * The socket's name has to be unique per session *and* per daemon:
     * two fleets on one machine both have an agent called `research`.
     * The directory is what is unique, so it is hashed into the name.
     * gsurf allows letters, digits, '-', '_' and '.', which an id is.
     */
    hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, dir, -1);
    hash[10] = '\0';
    self->control_name = g_strdup_printf("clawtilla-%s-%s", id, hash);

    return self;
}

const gchar *
clawt_browser_get_id(ClawtBrowser *self)
{
    g_return_val_if_fail(CLAWT_IS_BROWSER(self), NULL);
    return self->id;
}

const gchar *
clawt_browser_get_dir(ClawtBrowser *self)
{
    g_return_val_if_fail(CLAWT_IS_BROWSER(self), NULL);
    return self->dir;
}

void
clawt_browser_configure(ClawtBrowser *self, const gchar *home, gint width,
                        gint height, gint idle_minutes)
{
    g_return_if_fail(CLAWT_IS_BROWSER(self));

    g_mutex_lock(&self->state);
    g_free(self->home);
    self->home = g_strdup(home != NULL && *home != '\0' ? home : "about:blank");
    self->width = width > 0 ? width : 1280;
    self->height = height > 0 ? height : 800;
    self->idle_minutes = MAX(idle_minutes, 0);
    g_mutex_unlock(&self->state);
}

void
clawt_browser_set_gate(ClawtBrowser *self, const gchar *gate_socket,
                       const gchar *refusal)
{
    g_return_if_fail(CLAWT_IS_BROWSER(self));

    g_mutex_lock(&self->state);
    g_free(self->gate_socket);
    self->gate_socket = g_strdup(gate_socket);
    g_free(self->gate_refusal);
    self->gate_refusal = g_strdup(refusal);
    g_mutex_unlock(&self->state);
}

gchar *
clawt_browser_dup_gate_socket(ClawtBrowser *self)
{
    gchar *out;

    g_return_val_if_fail(CLAWT_IS_BROWSER(self), NULL);

    g_mutex_lock(&self->state);
    out = g_strdup(self->gate_socket);
    g_mutex_unlock(&self->state);
    return out;
}

void
clawt_browser_test_set_programs(ClawtBrowser *self, const gchar *xvfb,
                                const gchar *gsurf, const gchar *relay,
                                const gchar *x11_dir)
{
    g_return_if_fail(CLAWT_IS_BROWSER(self));

    g_free(self->test_xvfb);
    self->test_xvfb = g_strdup(xvfb);
    g_free(self->test_gsurf);
    self->test_gsurf = g_strdup(gsurf);
    g_free(self->test_relay);
    self->test_relay = g_strdup(relay);
    g_free(self->test_x11_dir);
    self->test_x11_dir = g_strdup(x11_dir);
}

/* Whether the browser must not run, and why. */
static gboolean
gate_refused(ClawtBrowser *self, GError **error)
{
    gboolean refused;

    g_mutex_lock(&self->state);
    refused = self->gate_refusal != NULL;
    if (refused)
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                    "this browser is for an agent on runtime.network: gated "
                    "and its egress gate could not be opened, so it is not "
                    "started on an open network instead: %s",
                    self->gate_refusal);
    g_mutex_unlock(&self->state);
    return refused;
}

void
clawt_browser_set_transport(ClawtBrowser *self, ClawtBrowserTransport transport,
                            gpointer user_data, GDestroyNotify destroy)
{
    g_return_if_fail(CLAWT_IS_BROWSER(self));

    if (self->transport_destroy != NULL)
        self->transport_destroy(self->transport_data);
    self->transport = transport;
    self->transport_data = user_data;
    self->transport_destroy = destroy;
}

gboolean
clawt_browser_is_running(ClawtBrowser *self)
{
    gboolean running;

    g_return_val_if_fail(CLAWT_IS_BROWSER(self), FALSE);

    if (self->transport != NULL)
        return TRUE;
    g_mutex_lock(&self->state);
    running = child_alive(self->gsurf) && child_alive(self->xvfb);
    g_mutex_unlock(&self->state);
    return running;
}

/*
 * Asks a boxed browser to end.  bwrap forwards no signals: SIGTERM to it
 * SIGKILLs everything inside, with whatever gsurf had not written yet.
 * The relay does forward them, and the box ends when it does.
 */
static void
end_boxed(GSubprocess *box)
{
    const gchar *identifier = box != NULL ? g_subprocess_get_identifier(box) : NULL;
    g_autoptr(GArray) below = NULL;
    gint waited;
    guint i;

    if (identifier == NULL)
        return;
    below = clawt_process_descendants((GPid)g_ascii_strtoll(identifier, NULL, 10));
    for (i = 0; i < below->len; i++) {
        GPid pid = g_array_index(below, GPid, i);
        g_autofree gchar *path = g_strdup_printf("/proc/%d/comm", (gint)pid);
        g_autofree gchar *comm = NULL;

        if (!g_file_get_contents(path, &comm, NULL, NULL) ||
            g_strcmp0(g_strstrip(comm), "clawtilla-relay") != 0)
            continue;
        kill(pid, SIGTERM);
        for (waited = 0; child_alive(box) && waited < BOX_STOP_WAIT_MS; waited += 50)
            g_usleep(50 * 1000);
        return;
    }
}

/* Called with lock held. */
static void
stop_locked(ClawtBrowser *self)
{
    GSubprocess *gsurf;
    GSubprocess *xvfb;
    g_autofree gchar *gate = NULL;
    g_autofree gchar *run_dir = NULL;

    g_mutex_lock(&self->state);
    gsurf = g_steal_pointer(&self->gsurf);
    xvfb = g_steal_pointer(&self->xvfb);
    gate = g_steal_pointer(&self->running_gate);
    run_dir = g_steal_pointer(&self->run_dir);
    g_clear_pointer(&self->socket_path, g_free);
    g_clear_pointer(&self->driver, g_free);
    /* A stopped browser has no page left for the secret to be on. */
    self->secret_hold = FALSE;
    g_mutex_unlock(&self->state);

    /* The browser first: it is a client of the X server. */
    if (gate != NULL)
        end_boxed(gsurf);
    end_child(gsurf);
    end_child(xvfb);
    if (run_dir != NULL)
        clawt_remove_tree(run_dir, g_get_user_runtime_dir(), NULL);
    g_clear_object(&gsurf);
    g_clear_object(&xvfb);
}

void
clawt_browser_stop(ClawtBrowser *self)
{
    g_return_if_fail(CLAWT_IS_BROWSER(self));

    g_mutex_lock(&self->lock);
    stop_locked(self);
    g_mutex_unlock(&self->lock);
}

/* The X server's display number, from its -displayfd pipe. */
static gint
read_display(GSubprocess *xvfb, GError **error)
{
    return clawt_display_read_displayfd(xvfb, START_TIMEOUT_MS, error);
}

/* The gsurf config: its profile, its window and its control socket. */
static gboolean
write_config(ClawtBrowser *self, const gchar *path, gboolean gated, GError **error)
{
    g_autofree gchar *data = g_build_filename(self->dir, "data", NULL);
    g_autofree gchar *cache = g_build_filename(self->dir, "cache", NULL);
    g_autofree gchar *downloads = g_build_filename(self->dir, "downloads", NULL);
    g_autofree gchar *cookies = g_build_filename(data, "cookies.sqlite", NULL);
    g_autofree gchar *home = NULL;
    g_autofree gchar *text = NULL;
    g_autofree gchar *network = NULL;
    gint width;
    gint height;

    g_mutex_lock(&self->state);
    home = g_strescape(self->home, NULL);
    width = self->width;
    height = self->height;
    g_mutex_unlock(&self->state);

    if (g_mkdir_with_parents(data, 0700) != 0 ||
        g_mkdir_with_parents(cache, 0700) != 0 ||
        g_mkdir_with_parents(downloads, 0700) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_RUNTIME_SPAWN,
                    "could not create the browser profile under %s: %s",
                    self->dir, g_strerror(errno));
        return FALSE;
    }

    /*
     * The way to the gate, for a boxed browser.  No host is exempted, so
     * loopback and private addresses are the gate's to judge as well; and
     * a request that went round the setting would find no network.
     */
    network = gated
        ? g_strdup_printf("network:\n"
                          "  proxy:\n"
                          "    mode: custom\n"
                          "    uri: \"http://127.0.0.1:%d\"\n",
                          CLAWT_EGRESS_PROXY_PORT)
        : g_strdup("");

    /* Strings are escaped and quoted: a home page with a colon or a '#'
     * is otherwise a different YAML document. */
    text = g_strdup_printf(
        "# Written by clawtilla for browser session %s; rewritten at every start.\n"
        "browser:\n"
        "  homepage: \"%s\"\n"
        "window:\n"
        "  title: clawtilla-%s\n"
        "  geometry: %dx%d\n"
        "storage:\n"
        "  cache_dir: \"%s\"\n"
        "  data_dir: \"%s\"\n"
        "  download_dir: \"%s\"\n"
        "  cookie_jar: \"%s\"\n"
        "control:\n"
        "  enabled: true\n"
        "  name: %s\n"
        "%s",
        self->id, home, self->id, width, height, cache, data, downloads,
        cookies, self->control_name, network);

    return g_file_set_contents_full(path, text, -1,
                                    G_FILE_SET_CONTENTS_CONSISTENT, 0600, error);
}

/* A directory to hide in the box, unless one hidden already covers it. */
static void
add_hidden(GPtrArray *hidden, const gchar *path)
{
    guint i;

    for (i = 0; i < hidden->len; i++)
        if (clawt_path_is_within(path, g_ptr_array_index(hidden, i)))
            return;
    g_ptr_array_add(hidden, g_strdup(path));
}

GStrv
clawt_browser_gated_argv(const gchar * const *argv, const gchar *bwrap,
                         const gchar *relay, const gchar *gate_socket,
                         const gchar *dir, const gchar *run_dir,
                         const gchar *x11_dir, gint display)
{
    GPtrArray *out;
    g_autoptr(GPtrArray) hidden = g_ptr_array_new_with_free_func(g_free);
    g_autofree gchar *runtime = NULL;
    g_autofree gchar *x11 = NULL;
    g_autofree gchar *x11_socket = NULL;
    const gchar *needed[6];
    guint i;
    guint j;

    g_return_val_if_fail(argv != NULL && argv[0] != NULL, NULL);
    g_return_val_if_fail(bwrap != NULL && relay != NULL, NULL);
    g_return_val_if_fail(gate_socket != NULL && dir != NULL, NULL);
    g_return_val_if_fail(run_dir != NULL && x11_dir != NULL, NULL);

    runtime = g_path_get_dirname(run_dir);
    x11 = clawt_canonicalize_missing(x11_dir);
    x11_socket = g_strdup_printf("%s/X%d", x11, display);

    out = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(out, g_strdup(bwrap));
    g_ptr_array_add(out, g_strdup("--dev-bind"));
    g_ptr_array_add(out, g_strdup("/"));
    g_ptr_array_add(out, g_strdup("/"));

    /*
     * 1. A network namespace holds no unix socket made in a file, and
     *    some of them do networking for whoever asks: systemd-resolved
     *    and nscd look names up -- a page naming a host nobody has is a
     *    message to that name's server -- and a D-Bus service fetches or
     *    opens a browser that is not in here.  They live in /run and the
     *    user's runtime directory, so those are empty.
     */
    add_hidden(hidden, "/run");
    {
        g_autofree gchar *real = clawt_canonicalize_missing(runtime);

        add_hidden(hidden, real);
    }
    for (i = 0; i < hidden->len; i++) {
        g_ptr_array_add(out, g_strdup("--tmpfs"));
        g_ptr_array_add(out, g_strdup(g_ptr_array_index(hidden, i)));
    }

    /* 2. Back on top, what the session needs that is under one of those. */
    needed[0] = run_dir;
    needed[1] = dir;
    needed[2] = gate_socket;
    needed[3] = relay;
    needed[4] = argv[0];
    needed[5] = NULL;
    for (i = 0; needed[i] != NULL; i++) {
        g_autofree gchar *real = clawt_canonicalize_missing(needed[i]);

        for (j = 0; j < hidden->len; j++) {
            if (!clawt_path_is_within(real, g_ptr_array_index(hidden, j)))
                continue;
            g_ptr_array_add(out, g_strdup("--bind"));
            g_ptr_array_add(out, g_strdup(real));
            g_ptr_array_add(out, g_strdup(real));
            break;
        }
    }

    /*
     * 3. Its own X server and no other: the abstract sockets stay behind
     *    with the host's network, and the directory of the others holds
     *    the operator's.
     */
    g_ptr_array_add(out, g_strdup("--tmpfs"));
    g_ptr_array_add(out, g_strdup(x11));
    g_ptr_array_add(out, g_strdup("--bind"));
    g_ptr_array_add(out, g_strdup(x11_socket));
    g_ptr_array_add(out, g_strdup(x11_socket));

    /*
     * 4. The wall.  Not --unshare-pid beside it: gsurf asks the kernel who
     *    is calling its control socket, and a caller outside its process
     *    namespace has no pid there, which it refuses as another user.
     */
    g_ptr_array_add(out, g_strdup("--unshare-net"));
    g_ptr_array_add(out, g_strdup("--die-with-parent"));
    g_ptr_array_add(out, g_strdup("--new-session"));
    g_ptr_array_add(out, g_strdup("--"));

    /* 5. The gate, on the namespace's own loopback, then the browser. */
    g_ptr_array_add(out, g_strdup(relay));
    g_ptr_array_add(out, g_strdup("--forward"));
    g_ptr_array_add(out, g_strdup_printf("127.0.0.1:%d=%s", CLAWT_EGRESS_PROXY_PORT,
                                         gate_socket));
    g_ptr_array_add(out, g_strdup("--"));
    for (i = 0; argv[i] != NULL; i++)
        g_ptr_array_add(out, g_strdup(argv[i]));
    g_ptr_array_add(out, NULL);

    return (GStrv)g_ptr_array_free(out, FALSE);
}

/*
 * The programs a gated browser is boxed with.  Looked for before anything
 * is started, and one missing refuses the start: the setting is a promise
 * about where the browser cannot go.
 */
static gboolean
resolve_box(ClawtBrowser *self, gchar **bwrap, gchar **relay, GError **error)
{
    *bwrap = g_find_program_in_path("bwrap");
    if (*bwrap == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                    "the browser of an agent on runtime.network: gated runs in "
                    "bubblewrap, and bwrap was not found; it is not started on "
                    "an open network instead -- the Fedora package is bubblewrap");
        return FALSE;
    }
    *relay = clawt_process_runtime_resolve_relay(self->test_relay);
    if (*relay == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                    "the browser of an agent on runtime.network: gated goes out "
                    "through clawtilla-relay, which was not found beside the "
                    "daemon or on PATH; it is not started on an open network "
                    "instead");
        return FALSE;
    }
    return TRUE;
}

/* start_locked() without its tidying up; called with lock held. */
static gboolean
start_session(ClawtBrowser *self, GError **error)
{
    g_autoptr(GSubprocessLauncher) xl = NULL;
    g_autoptr(GSubprocessLauncher) gl = NULL;
    g_autoptr(GSubprocess) xvfb = NULL;
    g_autoptr(GSubprocess) gsurf = NULL;
    g_autoptr(GHashTable) extra = NULL;
    g_auto(GStrv) environment = NULL;
    g_autofree gchar *xvfb_path = NULL;
    g_autofree gchar *gsurf_path = NULL;
    g_autofree gchar *config = NULL;
    g_autofree gchar *log = NULL;
    g_autofree gchar *xlog = NULL;
    g_autofree gchar *screen = NULL;
    g_autofree gchar *display = NULL;
    g_autofree gchar *socket_path = NULL;
    g_autofree gchar *home = NULL;
    g_autofree gchar *runtime = NULL;
    g_autofree gchar *gate = NULL;
    g_autofree gchar *bwrap = NULL;
    g_autofree gchar *relay = NULL;
    const gchar *x11_dir = self->test_x11_dir != NULL ? self->test_x11_dir
                                                      : "/tmp/.X11-unix";
    gboolean as_asked;
    gint number;
    gint waited;

    /*
     * Running is only good enough when it is running the way it is asked
     * for now: a browser started before its agent was gated still has the
     * whole network.
     */
    g_mutex_lock(&self->state);
    gate = g_strdup(self->gate_socket);
    as_asked = self->gate_refusal == NULL &&
               g_strcmp0(self->running_gate, gate) == 0;
    g_mutex_unlock(&self->state);

    if (as_asked && child_alive(self->gsurf) && child_alive(self->xvfb))
        return TRUE;
    if (!as_asked && child_alive(self->gsurf))
        g_message("browser %s: its agent's network changed; starting it again",
                  self->id);
    stop_locked(self);

    if (gate_refused(self, error))
        return FALSE;

    if (self->test_gsurf == NULL && !clawt_browser_build_available()) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                    "this clawtilla was built without GSURF=1, so it cannot "
                    "start a browser");
        return FALSE;
    }

    if (gate != NULL && !resolve_box(self, &bwrap, &relay, error))
        return FALSE;
    xvfb_path = self->test_xvfb != NULL ? g_strdup(self->test_xvfb)
                                        : resolve_xvfb(error);
    if (xvfb_path == NULL)
        return FALSE;
    gsurf_path = self->test_gsurf != NULL ? g_strdup(self->test_gsurf)
                                          : clawt_browser_resolve_gsurf(error);
    if (gsurf_path == NULL)
        return FALSE;

    if (g_mkdir_with_parents(self->dir, 0700) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_RUNTIME_SPAWN,
                    "could not create %s: %s", self->dir, g_strerror(errno));
        return FALSE;
    }

    config = g_build_filename(self->dir, "gsurf.yaml", NULL);
    if (!write_config(self, config, gate != NULL, error))
        return FALSE;

    /*
     * A boxed browser gets a runtime directory of its own: the user's
     * holds the sockets the box is there to keep it from, and gsurf's
     * control socket has to be somewhere both sides can see.
     */
    runtime = gate != NULL
        ? g_strdup_printf("%s/clawt-b-%s", g_get_user_runtime_dir(),
                          strrchr(self->control_name, '-') + 1)
        : g_strdup(g_get_user_runtime_dir());
    socket_path = g_strdup_printf("%s/gsurf/%s.sock", runtime, self->control_name);
    if (!clawt_check_socket_path(socket_path, error))
        return FALSE;

    /*
     * A control socket left by a gsurf that died (VENTURE #829): the
     * wait below asks only whether the path exists, so it found the old
     * file at once and the session was handed to a socket nothing was
     * listening on -- every call refused until a restart happened to
     * remove it.  Gone before the browser starts, so the wait waits for
     * this one.
     */
    if (!clawt_remove_stale_socket(socket_path, error))
        return FALSE;

    if (gate != NULL) {
        if (g_mkdir_with_parents(runtime, 0700) != 0) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_RUNTIME_SPAWN,
                        "could not create %s: %s", runtime, g_strerror(errno));
            return FALSE;
        }
        g_mutex_lock(&self->state);
        self->run_dir = g_strdup(runtime);
        g_mutex_unlock(&self->state);
    }

    /* The X server: its own display, its stderr kept for the reason it died. */
    g_mutex_lock(&self->state);
    screen = g_strdup_printf("%dx%dx24", self->width, self->height);
    home = g_strdup(self->home);
    g_mutex_unlock(&self->state);

    xlog = g_build_filename(self->dir, "xvfb.log", NULL);
    xl = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE);
    g_subprocess_launcher_set_stderr_file_path(xl, xlog);
    /*
     * TCP off; the abstract socket left on.  Without it X is reachable
     * only through /tmp/.X11-unix, which a daemon with a private /tmp
     * (a systemd unit's PrivateTmp, a sandbox) does not share with the
     * browser it starts -- measured: gsurf then never opens a window and
     * its control socket never appears.
     */
    {
        const gchar *argv[] = { xvfb_path, "-displayfd", "1", "-screen", "0", screen,
                                "-nolisten", "tcp", NULL };

        xvfb = spawn_lasting(xl, argv, error);
    }
    if (xvfb == NULL)
        return FALSE;

    number = read_display(xvfb, error);
    if (number < 0) {
        end_child(xvfb);
        return FALSE;
    }
    display = g_strdup_printf(":%d", number);

    /* In the box the abstract socket is gone, so this one has to be there. */
    if (gate != NULL) {
        g_autofree gchar *x11_socket = g_strdup_printf("%s/X%d", x11_dir, number);

        if (!g_file_test(x11_socket, G_FILE_TEST_EXISTS)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_RUNTIME_SPAWN,
                        "Xvfb made no socket at %s, which is the only way a "
                        "browser behind the egress gate can reach it (%s)",
                        x11_socket, xlog);
            end_child(xvfb);
            return FALSE;
        }
    }

    /* The browser. */
    extra = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    g_hash_table_insert(extra, g_strdup("DISPLAY"), g_strdup(display));
    g_hash_table_insert(extra, g_strdup("GDK_BACKEND"), g_strdup("x11"));
    g_hash_table_insert(extra, g_strdup("WAYLAND_DISPLAY"), g_strdup("no-wayland-here"));
    g_hash_table_insert(extra, g_strdup("XDG_RUNTIME_DIR"), g_strdup(runtime));
    g_hash_table_insert(extra, g_strdup("XDG_DATA_HOME"),
                        g_build_filename(self->dir, "data", NULL));
    g_hash_table_insert(extra, g_strdup("XDG_CACHE_HOME"),
                        g_build_filename(self->dir, "cache", NULL));
    g_hash_table_insert(extra, g_strdup("XDG_CONFIG_HOME"),
                        g_build_filename(self->dir, "config", NULL));
    /* GLib finds the bus by its usual address when it is only unset. */
    if (gate != NULL)
        g_hash_table_insert(extra, g_strdup("DBUS_SESSION_BUS_ADDRESS"),
                            g_strdup("disabled:"));
    environment = clawt_build_child_environment(extra);

    log = g_build_filename(self->dir, "gsurf.log", NULL);
    gl = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_INHERIT);
    g_subprocess_launcher_set_environ(gl, environment);
    g_subprocess_launcher_set_cwd(gl, self->dir);
    g_subprocess_launcher_set_stdout_file_path(gl, log);
    g_subprocess_launcher_set_stderr_file_path(gl, log);
    {
        const gchar *argv[] = { gsurf_path, "-c", config, "--no-c-config", "--no-modules",
                                home, NULL };

        if (gate != NULL) {
            g_auto(GStrv) boxed = clawt_browser_gated_argv(
                argv, bwrap, relay, gate, self->dir, runtime, x11_dir, number);

            gsurf = spawn_lasting(gl, (const gchar * const *)boxed, error);
        } else {
            gsurf = spawn_lasting(gl, argv, error);
        }
    }
    if (gsurf == NULL) {
        end_child(xvfb);
        return FALSE;
    }

    /* Its control socket appears once its window is up. */
    for (waited = 0; waited < START_TIMEOUT_MS; waited += 100) {
        if (g_file_test(socket_path, G_FILE_TEST_EXISTS))
            break;
        if (!child_alive(gsurf))
            break;
        g_usleep(100 * 1000);
    }

    if (!g_file_test(socket_path, G_FILE_TEST_EXISTS)) {
        g_autofree gchar *tail = NULL;
        gsize length = 0;

        if (g_file_get_contents(log, &tail, &length, NULL) && length > 400) {
            gchar *last = clawt_utf8_truncate(tail, 400, TRUE);

            g_free(tail);
            tail = last;
        }
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_RUNTIME_SPAWN,
                    "gsurf %s before its control socket appeared (%s)%s%s",
                    child_alive(gsurf) ? "did not answer within 20 seconds" : "exited",
                    log, tail != NULL ? ": " : "", tail != NULL ? g_strstrip(tail) : "");
        end_child(gsurf);
        end_child(xvfb);
        return FALSE;
    }

    g_mutex_lock(&self->state);
    self->xvfb = g_steal_pointer(&xvfb);
    self->gsurf = g_steal_pointer(&gsurf);
    g_free(self->socket_path);
    self->socket_path = g_steal_pointer(&socket_path);
    self->last_used = g_get_real_time() / G_USEC_PER_SEC;
    self->running_gate = g_steal_pointer(&gate);
    g_mutex_unlock(&self->state);

    g_message("browser %s: started gsurf on %s%s", self->id, display,
              bwrap != NULL ? ", behind the egress gate" : "");
    return TRUE;
}

/* Called with lock held. */
static gboolean
start_locked(ClawtBrowser *self, GError **error)
{
    if (start_session(self, error))
        return TRUE;

    /* What a start that got part of the way had made. */
    stop_locked(self);
    return FALSE;
}

gboolean
clawt_browser_start(ClawtBrowser *self, GError **error)
{
    gboolean ok;

    g_return_val_if_fail(CLAWT_IS_BROWSER(self), FALSE);

    if (self->transport != NULL)
        return !gate_refused(self, error);
    g_mutex_lock(&self->lock);
    ok = start_locked(self, error);
    g_mutex_unlock(&self->lock);
    return ok;
}

/*
 * Reads one line, refusing past REPLY_MAX_BYTES as it accumulates.
 * g_data_input_stream_read_line() grows its buffer until it finds a
 * newline, so a cap applied to what it returned would be a cap on memory
 * already spent.
 */
static gchar *
read_reply_line(GInputStream *in, GError **error)
{
    g_autoptr(GByteArray) line = g_byte_array_new();
    guint8 chunk[8192];

    for (;;) {
        gssize n = g_input_stream_read(in, chunk, sizeof(chunk), NULL, error);
        guint8 *newline;

        if (n < 0)
            return NULL;
        if (n == 0) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                        "the browser closed the connection without answering");
            return NULL;
        }
        newline = memchr(chunk, '\n', (gsize)n);
        g_byte_array_append(line, chunk, newline != NULL ? (guint)(newline - chunk)
                                                         : (guint)n);
        if (line->len > REPLY_MAX_BYTES) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                        "the browser's answer passed %d MiB; refused",
                        REPLY_MAX_BYTES / (1024 * 1024));
            return NULL;
        }
        if (newline != NULL) {
            g_byte_array_append(line, (const guint8 *)"", 1);
            return (gchar *)g_byte_array_free(g_steal_pointer(&line), FALSE);
        }
    }
}

/* One request on a fresh connection; called with lock held. */
static JsonNode *
socket_call(ClawtBrowser *self, const gchar *method, JsonNode *params,
            guint timeout_seconds, GError **error)
{
    g_autoptr(GSocketClient) client = g_socket_client_new();
    g_autoptr(GSocketAddress) address = NULL;
    g_autoptr(GSocketConnection) connection = NULL;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonGenerator) generator = json_generator_new();
    g_autoptr(JsonNode) request = NULL;
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autofree gchar *text = NULL;
    g_autofree gchar *line = NULL;
    g_autofree gchar *path = NULL;
    JsonObject *reply;
    gint64 id;

    g_mutex_lock(&self->state);
    path = g_strdup(self->socket_path);
    id = ++self->next_id;
    g_mutex_unlock(&self->state);

    if (path == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED,
                    "the browser session %s is not running", self->id);
        return NULL;
    }

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "jsonrpc");
    json_builder_add_string_value(builder, "2.0");
    json_builder_set_member_name(builder, "id");
    json_builder_add_int_value(builder, id);
    json_builder_set_member_name(builder, "method");
    json_builder_add_string_value(builder, method);
    if (params != NULL && JSON_NODE_HOLDS_OBJECT(params)) {
        json_builder_set_member_name(builder, "params");
        json_builder_add_value(builder, json_node_copy(params));
    }
    json_builder_end_object(builder);
    request = json_builder_get_root(builder);
    json_generator_set_root(generator, request);
    text = json_generator_to_data(generator, NULL);

    address = g_unix_socket_address_new(path);
    g_socket_client_set_timeout(client, timeout_seconds);
    connection = g_socket_client_connect(client, G_SOCKET_CONNECTABLE(address),
                                         NULL, error);
    if (connection == NULL)
        return NULL;
    g_socket_set_timeout(g_socket_connection_get_socket(connection), timeout_seconds);

    {
        gboolean written =
            g_output_stream_write_all(g_io_stream_get_output_stream(G_IO_STREAM(connection)),
                                      text, strlen(text), NULL, NULL, error) &&
            g_output_stream_write_all(g_io_stream_get_output_stream(G_IO_STREAM(connection)),
                                      "\n", 1, NULL, NULL, error);

        /* The line may carry a secret (page.fill_secret): wiped, not just freed. */
        memset(text, 0, strlen(text));
        if (!written)
            return NULL;
    }

    /* Events would arrive only after events.subscribe, which is never sent;
     * a line with another id is skipped all the same. */
    for (;;) {
        g_clear_pointer(&line, g_free);
        line = read_reply_line(g_io_stream_get_input_stream(G_IO_STREAM(connection)),
                               error);
        if (line == NULL)
            return NULL;
        if (!json_parser_load_from_data(parser, line, -1, error))
            return NULL;
        if (!JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)))
            continue;
        reply = json_node_get_object(json_parser_get_root(parser));
        if (reply == NULL || !json_object_has_member(reply, "id") ||
            json_object_get_int_member(reply, "id") != id)
            continue;
        break;
    }

    if (json_object_has_member(reply, "error")) {
        JsonObject *problem = json_object_get_object_member(reply, "error");
        const gchar *message = problem != NULL
            ? json_object_get_string_member_with_default(problem, "message", "failed")
            : "failed";

        /*
         * gsurf's -32003 is a refusal -- kiosk mode, or the secret hold --
         * and a caller deciding whether a page can be read needs to tell
         * "it said no" from "it did not answer".
         */
        g_set_error(error, CLAWT_ERROR,
                    problem != NULL &&
                    json_object_get_int_member_with_default(problem, "code", 0) == -32003
                        ? CLAWT_ERROR_PERMISSION_DENIED : CLAWT_ERROR_FAILED,
                    "%s: %s", method, message);
        return NULL;
    }

    if (!json_object_has_member(reply, "result"))
        return json_node_new(JSON_NODE_NULL);
    return json_node_copy(json_object_get_member(reply, "result"));
}

JsonNode *
clawt_browser_call(ClawtBrowser *self, const gchar *method, JsonNode *params,
                   guint timeout_seconds, GError **error)
{
    JsonNode *result;

    g_return_val_if_fail(CLAWT_IS_BROWSER(self), NULL);
    g_return_val_if_fail(method != NULL, NULL);

    g_mutex_lock(&self->state);
    self->last_used = g_get_real_time() / G_USEC_PER_SEC;
    g_mutex_unlock(&self->state);

    if (self->transport != NULL)
        return gate_refused(self, error)
            ? NULL
            : self->transport(self, method, params, error, self->transport_data);

    g_mutex_lock(&self->lock);
    if (!start_locked(self, error)) {
        g_mutex_unlock(&self->lock);
        return NULL;
    }
    result = socket_call(self, method, params, timeout_seconds > 0 ? timeout_seconds : 30,
                         error);
    g_mutex_unlock(&self->lock);
    return result;
}

/* A string result, or NULL. */
static gchar *
call_string(ClawtBrowser *self, const gchar *method, JsonNode *params, guint timeout)
{
    g_autoptr(JsonNode) result = clawt_browser_call(self, method, params, timeout, NULL);

    if (result == NULL || !JSON_NODE_HOLDS_VALUE(result) ||
        json_node_get_value_type(result) != G_TYPE_STRING)
        return NULL;
    return g_strdup(json_node_get_string(result));
}

void
clawt_browser_refresh_page(ClawtBrowser *self)
{
    g_autofree gchar *uri = NULL;
    g_autofree gchar *title = NULL;

    g_return_if_fail(CLAWT_IS_BROWSER(self));

    if (!clawt_browser_is_running(self))
        return;
    uri = call_string(self, "page.uri", NULL, 5);
    title = call_string(self, "page.title", NULL, 5);

    g_mutex_lock(&self->state);
    if (uri != NULL) {
        g_free(self->uri);
        self->uri = g_steal_pointer(&uri);
    }
    if (title != NULL) {
        g_free(self->title);
        self->title = g_steal_pointer(&title);
    }
    g_mutex_unlock(&self->state);
}

gchar *
clawt_browser_dup_uri(ClawtBrowser *self)
{
    gchar *out;

    g_return_val_if_fail(CLAWT_IS_BROWSER(self), NULL);
    g_mutex_lock(&self->state);
    out = g_strdup(self->uri);
    g_mutex_unlock(&self->state);
    return out;
}

gchar *
clawt_browser_dup_title(ClawtBrowser *self)
{
    gchar *out;

    g_return_val_if_fail(CLAWT_IS_BROWSER(self), NULL);
    g_mutex_lock(&self->state);
    out = g_strdup(self->title);
    g_mutex_unlock(&self->state);
    return out;
}

gint64
clawt_browser_get_last_used(ClawtBrowser *self)
{
    gint64 out;

    g_return_val_if_fail(CLAWT_IS_BROWSER(self), 0);
    g_mutex_lock(&self->state);
    out = self->last_used;
    g_mutex_unlock(&self->state);
    return out;
}

gboolean
clawt_browser_is_idle(ClawtBrowser *self, gint64 now)
{
    gboolean idle;

    g_return_val_if_fail(CLAWT_IS_BROWSER(self), FALSE);

    if (self->transport != NULL || !clawt_browser_is_running(self))
        return FALSE;
    g_mutex_lock(&self->state);
    idle = self->idle_minutes > 0 &&
           now - self->last_used >= (gint64)self->idle_minutes * 60;
    g_mutex_unlock(&self->state);
    return idle;
}

/* Called with state held. */
static gboolean
driver_current(ClawtBrowser *self, gint64 now)
{
    return self->driver != NULL &&
           now - self->driver_seen < CLAWT_BROWSER_DRIVER_LEASE_SECONDS;
}

gboolean
clawt_browser_claim(ClawtBrowser *self, const gchar *agent_id, gint64 now,
                    GError **error)
{
    gboolean ok = TRUE;

    g_return_val_if_fail(CLAWT_IS_BROWSER(self), FALSE);
    g_return_val_if_fail(agent_id != NULL, FALSE);

    g_mutex_lock(&self->state);
    if (driver_current(self, now) && g_strcmp0(self->driver, agent_id) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                    "%s is driving the shared browser '%s' right now. Try again "
                    "in a minute, or ask %s to call clawtilla_browser_release when "
                    "it is done; a claim lapses on its own after %d seconds "
                    "without a call.",
                    self->driver, self->id, self->driver,
                    CLAWT_BROWSER_DRIVER_LEASE_SECONDS);
        ok = FALSE;
    } else {
        g_free(self->driver);
        self->driver = g_strdup(agent_id);
        self->driver_seen = now;
    }
    g_mutex_unlock(&self->state);
    return ok;
}

gboolean
clawt_browser_release(ClawtBrowser *self, const gchar *agent_id)
{
    gboolean held;

    g_return_val_if_fail(CLAWT_IS_BROWSER(self), FALSE);

    g_mutex_lock(&self->state);
    held = g_strcmp0(self->driver, agent_id) == 0;
    if (held)
        g_clear_pointer(&self->driver, g_free);
    g_mutex_unlock(&self->state);
    return held;
}

gchar *
clawt_browser_dup_driver(ClawtBrowser *self, gint64 now)
{
    gchar *out = NULL;

    g_return_val_if_fail(CLAWT_IS_BROWSER(self), NULL);
    g_mutex_lock(&self->state);
    if (driver_current(self, now))
        out = g_strdup(self->driver);
    g_mutex_unlock(&self->state);
    return out;
}

/* ── Secrets on the page ──────────────────────────────────────────── */

gboolean
clawt_browser_fill_secret(ClawtBrowser *self, const gchar *selector, const gchar *value,
                          gboolean submit, const gchar *name, const gchar *host,
                          GError **error)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonNode) params = NULL;
    g_autoptr(JsonNode) result = NULL;
    JsonObject *object;

    g_return_val_if_fail(CLAWT_IS_BROWSER(self), FALSE);
    g_return_val_if_fail(selector != NULL, FALSE);
    g_return_val_if_fail(value != NULL, FALSE);

    /* 1. The hold first: a fill that fails half-way may have typed part
     *    of the secret already, so nothing may read the page from here. */
    g_mutex_lock(&self->state);
    self->secret_hold = TRUE;
    g_mutex_unlock(&self->state);

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "selector");
    json_builder_add_string_value(builder, selector);
    json_builder_set_member_name(builder, "text");
    json_builder_add_string_value(builder, value);
    json_builder_set_member_name(builder, "submit");
    json_builder_add_boolean_value(builder, submit);
    /* gsurf checks it again once it has found the field: the page may
     * have moved since the caller read its address. */
    if (host != NULL && *host != '\0') {
        json_builder_set_member_name(builder, "host");
        json_builder_add_string_value(builder, host);
    }
    json_builder_end_object(builder);
    params = json_builder_get_root(builder);

    /* 2. gsurf types it as key input and holds the page itself. */
    result = clawt_browser_call(self, "page.fill_secret", params, 60, error);

    /* Our copy of the value, wiped rather than left for the allocator. */
    object = json_node_get_object(params);
    {
        gchar *copy = (gchar *)json_object_get_string_member(object, "text");

        if (copy != NULL)
            memset(copy, 0, strlen(copy));
    }
    if (result == NULL)
        return FALSE;

    /* 3. What the clients show: which entry, where, when -- no value. */
    g_mutex_lock(&self->state);
    g_free(self->fill_name);
    self->fill_name = g_strdup(name);
    g_free(self->fill_host);
    self->fill_host = g_strdup(host);
    self->fill_at = g_get_real_time() / G_USEC_PER_SEC;
    g_mutex_unlock(&self->state);
    return TRUE;
}

gboolean
clawt_browser_get_secret_hold(ClawtBrowser *self)
{
    gboolean held;

    g_return_val_if_fail(CLAWT_IS_BROWSER(self), TRUE);

    g_mutex_lock(&self->state);
    held = self->secret_hold;
    g_mutex_unlock(&self->state);
    return held;
}

gboolean
clawt_browser_secret_held(ClawtBrowser *self)
{
    g_autoptr(JsonNode) result = NULL;
    gboolean lifted;

    g_return_val_if_fail(CLAWT_IS_BROWSER(self), TRUE);

    if (!clawt_browser_get_secret_hold(self))
        return FALSE;

    /*
     * Lifted only on gsurf's word that its own hold is gone -- the page
     * navigated.  Anything else, an error, a reply without the member, a
     * browser that will not answer, keeps it: fail closed.
     */
    result = clawt_browser_call(self, "page.secret_hold", NULL, 10, NULL);
    lifted = result != NULL && JSON_NODE_HOLDS_OBJECT(result) &&
             json_object_has_member(json_node_get_object(result), "secret_hold") &&
             !json_object_get_boolean_member(json_node_get_object(result), "secret_hold");
    if (!lifted)
        return TRUE;

    g_mutex_lock(&self->state);
    self->secret_hold = FALSE;
    g_mutex_unlock(&self->state);
    return FALSE;
}

gboolean
clawt_browser_dup_last_fill(ClawtBrowser *self, gchar **out_name, gchar **out_host,
                            gint64 *out_at)
{
    gboolean any;

    g_return_val_if_fail(CLAWT_IS_BROWSER(self), FALSE);

    g_mutex_lock(&self->state);
    any = self->fill_name != NULL;
    if (out_name != NULL)
        *out_name = g_strdup(self->fill_name);
    if (out_host != NULL)
        *out_host = g_strdup(self->fill_host);
    if (out_at != NULL)
        *out_at = self->fill_at;
    g_mutex_unlock(&self->state);
    return any;
}

GBytes *
clawt_browser_screenshot(ClawtBrowser *self, GError **error)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonNode) params = NULL;
    g_autoptr(JsonNode) result = NULL;
    const gchar *encoded;
    guchar *decoded;
    gsize length = 0;

    g_return_val_if_fail(CLAWT_IS_BROWSER(self), NULL);

    /* Refused here as well as in gsurf: two walls, one per process. */
    if (clawt_browser_secret_held(self)) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                            CLAWT_BROWSER_SECRET_HOLD_MESSAGE);
        return NULL;
    }

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "inline");
    json_builder_add_boolean_value(builder, TRUE);
    json_builder_end_object(builder);
    params = json_builder_get_root(builder);

    result = clawt_browser_call(self, "page.screenshot", params, 30, error);
    if (result == NULL)
        return NULL;

    encoded = JSON_NODE_HOLDS_OBJECT(result)
        ? json_object_get_string_member_with_default(json_node_get_object(result),
                                                     "png_base64", NULL)
        : NULL;
    if (encoded == NULL || *encoded == '\0') {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                    "the browser answered page.screenshot without a picture "
                    "(gsurf older than 0.5.10?)");
        return NULL;
    }

    decoded = g_base64_decode(encoded, &length);
    return g_bytes_new_take(decoded, length);
}

gboolean
clawt_browser_wait_loaded(ClawtBrowser *self, guint timeout_seconds)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonNode) params = NULL;
    gint64 deadline = g_get_monotonic_time() + (gint64)timeout_seconds * G_USEC_PER_SEC;

    g_return_val_if_fail(CLAWT_IS_BROWSER(self), FALSE);

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "script");
    json_builder_add_string_value(builder, "document.readyState");
    json_builder_end_object(builder);
    params = json_builder_get_root(builder);

    /* A beat first: a click that navigates has not started the load yet. */
    g_usleep(250 * 1000);
    while (g_get_monotonic_time() < deadline) {
        g_autofree gchar *state = call_string(self, "page.eval", params, 5);

        if (g_strcmp0(state, "complete") == 0)
            return TRUE;
        g_usleep(250 * 1000);
    }
    return FALSE;
}

/*
 * Which document is showing, and how far it has loaded: one eval, read
 * as "<readyState> <timeOrigin> <href>".  Every new document has its own
 * performance.timeOrigin, so a reload of the same address is told apart
 * from the page it replaced; a jump within the page (#anchor) keeps the
 * document but changes the address.
 */
#define DOCUMENT_SCRIPT \
    "document.readyState + ' ' + performance.timeOrigin + ' ' + location.href"

/* The page's state (TRUE) split into its readyState and identity. */
static gboolean
read_document(ClawtBrowser *self, gchar **state, gchar **identity)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonNode) params = NULL;
    g_autofree gchar *line = NULL;
    const gchar *space;

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "script");
    json_builder_add_string_value(builder, DOCUMENT_SCRIPT);
    json_builder_end_object(builder);
    params = json_builder_get_root(builder);

    line = call_string(self, "page.eval", params, 5);
    if (line == NULL || (space = strchr(line, ' ')) == NULL)
        return FALSE;
    *state = g_strndup(line, (gsize)(space - line));
    *identity = g_strdup(space + 1);
    return TRUE;
}

gchar *
clawt_browser_url_refusal(const gchar          *url,
                          ClawtRuntimeNetwork   network,
                          ClawtEgressAllowlist *allow)
{
    g_autoptr(GUri) uri = NULL;
    g_autoptr(GPtrArray) addresses = NULL;
    g_autoptr(GInetAddress) literal = NULL;
    g_autofree gchar *why = NULL;
    const gchar *scheme;
    const gchar *host;
    const gchar *c;
    gint port;

    if (url == NULL || *url == '\0')
        return g_strdup("Give a url to open.");

    /*
     * 1. Characters the browser reads differently from GUri -- it drops a
     *    tab or newline and takes a backslash for a slash -- would have it
     *    open another address than the one judged below.
     */
    for (c = url; *c != '\0' && *c != '?' && *c != '#'; c++)
        if (g_ascii_iscntrl(*c) || *c == '\\')
            return g_strdup("That url has a control character or a backslash "
                            "in it; write it without.");

    /* 2. The scheme. */
    scheme = g_uri_peek_scheme(url);

    if (g_ascii_strcasecmp(url, "about:blank") == 0)
        return NULL;

    /*
     * A data: page is the caller's own markup, and markup loads things:
     * a frame on a private address, then a screenshot.  With a network
     * of its own to keep to, the agent does not get to write one.
     */
    if (g_strcmp0(scheme, "data") == 0)
        return network == CLAWT_RUNTIME_NETWORK_OPEN ? NULL : g_strdup(
            "Your browser does not open data: pages, because what such a "
            "page loads would not go through your network's limits "
            "(runtime.network).");

    if (g_strcmp0(scheme, "http") != 0 && g_strcmp0(scheme, "https") != 0)
        return g_strdup_printf(
            "Your browser opens http and https pages, not %s: ones. It runs "
            "outside your computer, so it is not a way to read files; use "
            "your own file tools for those.",
            scheme != NULL ? scheme : "schemeless");

    uri = g_uri_parse(url, G_URI_FLAGS_PARSE_RELAXED | G_URI_FLAGS_ENCODED,
                      NULL);
    host = uri != NULL ? g_uri_get_host(uri) : NULL;

    if (host == NULL || *host == '\0')
        return g_strdup("That url names no host.");

    /* 3. The host, for an agent whose network is not the machine's own. */
    switch (network) {
    case CLAWT_RUNTIME_NETWORK_OPEN:
        return NULL;

    case CLAWT_RUNTIME_NETWORK_NONE:
        return g_strdup("You have no network (runtime.network is none), and "
                        "your browser is not a way round that.");

    case CLAWT_RUNTIME_NETWORK_GATED:
        break;
    }

    port = g_uri_get_port(uri);
    if (port < 0)
        port = g_strcmp0(scheme, "https") == 0 ? 443 : 80;

    literal = g_inet_address_new_from_string(host);
    addresses = g_ptr_array_new_with_free_func(g_object_unref);

    if (literal != NULL) {
        g_ptr_array_add(addresses, g_object_ref(literal));
    } else {
        g_autoptr(GResolver) resolver = g_resolver_get_default();
        GList *found = g_resolver_lookup_by_name(resolver, host, NULL, NULL);
        GList *l;

        for (l = found; l != NULL; l = l->next)
            g_ptr_array_add(addresses, g_object_ref(l->data));
        g_resolver_free_addresses(found);
    }

    why = clawt_egress_decide(host, (guint16)port, addresses, allow);
    if (why == NULL)
        return NULL;

    return g_strdup_printf(
        "Your browser is held to what your egress gate allows, and it does "
        "not allow this: %s. If you need it, ask your operator to add it to "
        "egress.allow.", why);
}

/* Whether @url is the session's home, which the operator chose. */
static gboolean
is_home(ClawtBrowser *self, const gchar *url)
{
    g_autofree gchar *home = NULL;
    const gchar *rest;

    g_mutex_lock(&self->state);
    home = g_strdup(self->home);
    g_mutex_unlock(&self->state);

    if (home == NULL || *home == '\0' || !g_str_has_prefix(url, home))
        return FALSE;

    /* The browser puts a slash after a bare host. */
    rest = url + strlen(home);
    return *rest == '\0' || g_strcmp0(rest, "/") == 0;
}

gchar *
clawt_browser_open_refusal(ClawtBrowser         *self,
                           const gchar          *url,
                           ClawtRuntimeNetwork   network,
                           ClawtEgressAllowlist *allow)
{
    g_return_val_if_fail(CLAWT_IS_BROWSER(self), NULL);

    if (url != NULL && is_home(self, url))
        return NULL;

    return clawt_browser_url_refusal(url, network, allow);
}

gchar *
clawt_browser_page_refusal(ClawtBrowser         *self,
                           ClawtRuntimeNetwork   network,
                           ClawtEgressAllowlist *allow)
{
    g_autofree gchar *uri = NULL;
    g_autofree gchar *why = NULL;
    g_autoptr(JsonNode) params = NULL;
    g_autoptr(JsonNode) left = NULL;
    JsonObject *object;

    g_return_val_if_fail(CLAWT_IS_BROWSER(self), NULL);

    /* Not running: it will start on its home. */
    if (!clawt_browser_is_running(self))
        return NULL;

    clawt_browser_refresh_page(self);
    uri = clawt_browser_dup_uri(self);

    if (uri == NULL || *uri == '\0')
        return NULL;

    why = clawt_browser_open_refusal(self, uri, network, allow);
    if (why == NULL)
        return NULL;

    object = json_object_new();
    json_object_set_string_member(object, "uri", "about:blank");
    params = json_node_new(JSON_NODE_OBJECT);
    json_node_take_object(params, object);
    left = clawt_browser_call(self, "navigate", params, 30, NULL);

    return g_strdup_printf("The page your browser ended up on is not one you "
                           "may see, so it was closed. %s", why);
}

JsonNode *
clawt_browser_navigate(ClawtBrowser *self, const gchar *uri, guint timeout_seconds,
                       gboolean *loaded, GError **error)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonNode) params = NULL;
    g_autofree gchar *before_state = NULL;
    g_autofree gchar *before = NULL;
    JsonNode *result;
    gint64 deadline;
    gboolean done = FALSE;

    g_return_val_if_fail(CLAWT_IS_BROWSER(self), NULL);
    g_return_val_if_fail(uri != NULL, NULL);

    if (loaded != NULL)
        *loaded = FALSE;

    /*
     * 1. The document showing now.  Unread (no session yet, or a secret
     *    hold refusing scripts) is fine: a session's first page and a
     *    held page are both replaced by a new document anyway.
     */
    if (clawt_browser_is_running(self))
        (void)read_document(self, &before_state, &before);

    /* 2. The navigation itself: gsurf answers when it is handed over. */
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "uri");
    json_builder_add_string_value(builder, uri);
    json_builder_end_object(builder);
    params = json_builder_get_root(builder);
    result = clawt_browser_call(self, "navigate", params, 30, error);
    if (result == NULL)
        return NULL;

    /*
     * 3. Loaded means a different document (or address) that is
     *    complete.  readyState alone is not enough: until the engine
     *    commits the new page, the old one -- about:blank on a cold
     *    start -- answers "complete", and the caller reads the wrong
     *    page.
     */
    deadline = g_get_monotonic_time() + (gint64)timeout_seconds * G_USEC_PER_SEC;
    while (!done && g_get_monotonic_time() < deadline) {
        g_autofree gchar *state = NULL;
        g_autofree gchar *identity = NULL;

        g_usleep(250 * 1000);
        if (!read_document(self, &state, &identity))
            continue;
        /* Unread before (a cold start), the only page that is not the
         * one asked for is the blank one a new view starts on. */
        done = g_strcmp0(state, "complete") == 0 &&
               (before != NULL ? g_strcmp0(identity, before) != 0
                               : g_str_has_prefix(uri, "about:") ||
                                 !g_str_has_suffix(identity, " about:blank"));
    }
    if (loaded != NULL)
        *loaded = done;
    return result;
}

/* ── What the clients draw ─────────────────────────────────────────── */

JsonObject *
clawt_browser_list_find(JsonObject *reply, const gchar *agent_id)
{
    JsonArray *sessions;
    guint i;

    if (reply == NULL || agent_id == NULL || !json_object_has_member(reply, "sessions"))
        return NULL;
    sessions = json_object_get_array_member(reply, "sessions");
    for (i = 0; sessions != NULL && i < json_array_get_length(sessions); i++) {
        JsonObject *session = json_array_get_object_element(sessions, i);
        JsonArray *agents = session != NULL && json_object_has_member(session, "agents")
            ? json_object_get_array_member(session, "agents") : NULL;
        guint j;

        for (j = 0; agents != NULL && j < json_array_get_length(agents); j++) {
            if (g_strcmp0(json_array_get_string_element(agents, j), agent_id) == 0)
                return session;
        }
    }
    return NULL;
}

gchar *
clawt_browser_session_line(JsonObject *session)
{
    const gchar *uri;
    const gchar *title;
    const gchar *driver;
    GString *line;

    if (session == NULL || !json_object_get_boolean_member_with_default(session, "running",
                                                                        FALSE))
        return g_strdup("Not running. It starts on the agent's first browser call, "
                        "or when you open a page here.");

    uri = json_object_get_string_member_with_default(session, "uri", "");
    title = json_object_get_string_member_with_default(session, "title", "");
    driver = json_object_get_string_member_with_default(session, "driver", "");

    line = g_string_new("Running");
    if (*title != '\0')
        g_string_append_printf(line, " \xe2\x80\x94 %s", title);
    if (*uri != '\0')
        g_string_append_printf(line, *title != '\0' ? " (%s)" : " \xe2\x80\x94 %s", uri);
    if (*driver != '\0')
        g_string_append_printf(line, " \xe2\x80\x94 driven by %s", driver);
    {
        g_autofree gchar *filled = clawt_browser_fill_line(session, g_get_real_time());

        if (filled != NULL)
            g_string_append_printf(line, "\n%s", filled);
    }
    return g_string_free(line, FALSE);
}

gchar *
clawt_browser_fill_line(JsonObject *session, gint64 now)
{
    JsonObject *fill;
    const gchar *name;
    const gchar *host;
    g_autofree gchar *ago = NULL;

    if (session == NULL || !json_object_has_member(session, "last_fill") ||
        !JSON_NODE_HOLDS_OBJECT(json_object_get_member(session, "last_fill")))
        return NULL;
    fill = json_object_get_object_member(session, "last_fill");
    name = json_object_get_string_member_with_default(fill, "name", "");
    host = json_object_get_string_member_with_default(fill, "host", "");
    ago = clawt_time_ago_label(json_object_get_int_member_with_default(fill, "at", 0) *
                               G_USEC_PER_SEC, now);

    if (json_object_get_boolean_member_with_default(session, "secret_hold", FALSE))
        return g_strdup_printf("Secret %s filled on %s %s \xe2\x80\x94 no picture until "
                               "the page changes.", name, *host != '\0' ? host : "this page",
                               ago);
    return g_strdup_printf("Last secret filled: %s on %s, %s.", name,
                           *host != '\0' ? host : "a page", ago);
}

gchar *
clawt_vault_entry_label(JsonObject *entry)
{
    GString *label;
    JsonArray *sites;
    const gchar *description;
    guint i;

    g_return_val_if_fail(entry != NULL, NULL);

    label = g_string_new(json_object_get_string_member_with_default(entry, "name", ""));
    g_string_append(label, g_strcmp0(json_object_get_string_member_with_default(
                                         entry, "kind", "password"), "totp") == 0
                               ? " \xe2\x80\x94 a one-time code"
                               : " \xe2\x80\x94 a password");
    sites = json_object_has_member(entry, "sites")
        ? json_object_get_array_member(entry, "sites") : NULL;
    for (i = 0; sites != NULL && i < json_array_get_length(sites); i++)
        g_string_append_printf(label, "%s%s", i == 0 ? ", on " : ", ",
                               json_array_get_string_element(sites, i));
    description = json_object_get_string_member_with_default(entry, "description", "");
    if (*description != '\0')
        g_string_append_printf(label, ": %s", description);
    return g_string_free(label, FALSE);
}

gchar *
clawt_vault_grants_with(JsonObject *reply, const gchar *name, gboolean granted)
{
    JsonArray *entries;
    GString *out = g_string_new(NULL);
    guint i;

    entries = reply != NULL && json_object_has_member(reply, "entries")
        ? json_object_get_array_member(reply, "entries") : NULL;
    for (i = 0; entries != NULL && i < json_array_get_length(entries); i++) {
        JsonObject *entry = json_array_get_object_element(entries, i);
        const gchar *entry_name = json_object_get_string_member_with_default(entry, "name",
                                                                             "");
        gboolean on = g_strcmp0(entry_name, name) == 0
            ? granted
            : json_object_get_boolean_member_with_default(entry, "granted", FALSE);

        if (on && *entry_name != '\0')
            g_string_append_printf(out, "%s%s", out->len > 0 ? "," : "", entry_name);
    }
    return g_string_free(out, FALSE);
}

void
clawt_vault_set_granted(JsonObject *reply, const gchar *name, gboolean granted)
{
    JsonArray *entries = reply != NULL && json_object_has_member(reply, "entries")
        ? json_object_get_array_member(reply, "entries") : NULL;
    guint i;

    for (i = 0; entries != NULL && i < json_array_get_length(entries); i++) {
        JsonObject *entry = json_array_get_object_element(entries, i);

        if (g_strcmp0(json_object_get_string_member_with_default(entry, "name", ""),
                      name) == 0)
            json_object_set_boolean_member(entry, "granted", granted);
    }
}

/* ── The manager ──────────────────────────────────────────────────── */

struct _ClawtBrowserManager {
    GObject                parent_instance;

    gchar                 *root;
    GMutex                 lock;
    GHashTable            *sessions;    /* key -> ClawtBrowser */
    ClawtBrowserTransport  transport;
    gpointer               transport_data;
    ClawtBrowserPrepareFunc prepare;
    gpointer               prepare_data;
};

G_DEFINE_FINAL_TYPE(ClawtBrowserManager, clawt_browser_manager, G_TYPE_OBJECT)

static void
clawt_browser_manager_finalize(GObject *object)
{
    ClawtBrowserManager *self = CLAWT_BROWSER_MANAGER(object);

    g_hash_table_unref(self->sessions);
    g_free(self->root);
    g_mutex_clear(&self->lock);

    G_OBJECT_CLASS(clawt_browser_manager_parent_class)->finalize(object);
}

static void
clawt_browser_manager_class_init(ClawtBrowserManagerClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = clawt_browser_manager_finalize;
}

static void
clawt_browser_manager_init(ClawtBrowserManager *self)
{
    g_mutex_init(&self->lock);
    self->sessions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                           g_object_unref);
}

ClawtBrowserManager *
clawt_browser_manager_new(const gchar *root)
{
    ClawtBrowserManager *self;

    g_return_val_if_fail(root != NULL, NULL);

    self = g_object_new(CLAWT_TYPE_BROWSER_MANAGER, NULL);
    self->root = g_strdup(root);
    return self;
}

gchar *
clawt_browser_manager_session_key(ClawtBrowserMode mode, const gchar *agent_id,
                                  const gchar *use)
{
    switch (mode) {
    case CLAWT_BROWSER_NONE:
        return NULL;
    case CLAWT_BROWSER_OWN:
        return agent_id != NULL ? g_strdup_printf("agent:%s", agent_id) : NULL;
    case CLAWT_BROWSER_SHARED:
        return (use != NULL && *use != '\0') ? g_strdup_printf("shared:%s", use) : NULL;
    }
    return NULL;
}

ClawtBrowser *
clawt_browser_manager_obtain(ClawtBrowserManager *self, const gchar *key)
{
    ClawtBrowser *browser;

    g_return_val_if_fail(CLAWT_IS_BROWSER_MANAGER(self), NULL);
    g_return_val_if_fail(key != NULL, NULL);

    g_mutex_lock(&self->lock);
    browser = g_hash_table_lookup(self->sessions, key);
    if (browser == NULL) {
        const gchar *colon = strchr(key, ':');
        const gchar *id = colon != NULL ? colon + 1 : key;
        g_autofree gchar *leaf = NULL;
        g_autofree gchar *dir = NULL;

        /*
         * agent.<id> and shared.<id>: an agent and a shared session may have
         * the same id, and must not end up sharing a profile -- a dot no id
         * can hold keeps the two apart, as computers do.
         */
        leaf = g_strdup_printf("%s.%s", g_str_has_prefix(key, "shared:") ? "shared"
                                                                         : "agent", id);
        dir = g_build_filename(self->root, leaf, NULL);
        browser = clawt_browser_new(id, dir);
        if (self->transport != NULL)
            clawt_browser_set_transport(browser, self->transport,
                                        self->transport_data, NULL);
        g_hash_table_insert(self->sessions, g_strdup(key), browser);
    }
    g_object_ref(browser);
    g_mutex_unlock(&self->lock);

    if (self->prepare != NULL)
        self->prepare(browser, key, self->prepare_data);

    return browser;
}

void
clawt_browser_manager_set_prepare(ClawtBrowserManager *self,
                                  ClawtBrowserPrepareFunc prepare,
                                  gpointer user_data)
{
    g_return_if_fail(CLAWT_IS_BROWSER_MANAGER(self));

    self->prepare = prepare;
    self->prepare_data = user_data;
}

ClawtBrowser *
clawt_browser_manager_lookup(ClawtBrowserManager *self, const gchar *key)
{
    ClawtBrowser *browser;

    g_return_val_if_fail(CLAWT_IS_BROWSER_MANAGER(self), NULL);

    if (key == NULL)
        return NULL;
    g_mutex_lock(&self->lock);
    browser = g_hash_table_lookup(self->sessions, key);
    if (browser != NULL)
        g_object_ref(browser);
    g_mutex_unlock(&self->lock);
    return browser;
}

static gint
compare_by_id(gconstpointer a, gconstpointer b)
{
    ClawtBrowser *left = *(ClawtBrowser *const *)a;
    ClawtBrowser *right = *(ClawtBrowser *const *)b;

    return g_strcmp0(left->dir, right->dir);
}

GPtrArray *
clawt_browser_manager_list(ClawtBrowserManager *self)
{
    GPtrArray *out = g_ptr_array_new_with_free_func(g_object_unref);
    GHashTableIter iter;
    gpointer value;

    g_return_val_if_fail(CLAWT_IS_BROWSER_MANAGER(self), out);

    g_mutex_lock(&self->lock);
    g_hash_table_iter_init(&iter, self->sessions);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        g_ptr_array_add(out, g_object_ref(value));
    g_mutex_unlock(&self->lock);

    g_ptr_array_sort(out, compare_by_id);
    return out;
}

void
clawt_browser_manager_set_transport(ClawtBrowserManager *self,
                                    ClawtBrowserTransport transport,
                                    gpointer user_data)
{
    g_return_if_fail(CLAWT_IS_BROWSER_MANAGER(self));

    self->transport = transport;
    self->transport_data = user_data;
}

void
clawt_browser_manager_stop_all(ClawtBrowserManager *self)
{
    g_autoptr(GPtrArray) all = NULL;
    guint i;

    g_return_if_fail(CLAWT_IS_BROWSER_MANAGER(self));

    all = clawt_browser_manager_list(self);
    for (i = 0; i < all->len; i++)
        clawt_browser_stop(g_ptr_array_index(all, i));
}
