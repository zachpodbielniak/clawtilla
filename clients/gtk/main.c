/*
 * main.c - clawtilla-gtk, the desktop client
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Deliberately thin, like the daemon's own main: the client holds no
 * transports and no state of its own, only a ClawtClient.  Everything it
 * shows comes from the daemon, so two clients open at once agree with
 * each other rather than each having their own idea of the fleet.
 */

#include "clawt-gtk.h"
#include "clawt-window-private.h"

#include <signal.h>
#include <stdlib.h>

static gchar *opt_socket_path = NULL;
static gchar *opt_profile = NULL;
static gchar *opt_host = NULL;
static gint opt_port = 0;
static gchar *opt_token = NULL;
static gboolean opt_version = FALSE;
static gboolean opt_license = FALSE;
static gchar *opt_open = NULL;
static gboolean opt_office = FALSE;
static gchar *opt_settings = NULL;
static gboolean opt_point = FALSE;
static gchar *opt_point_agent = NULL;
static gboolean opt_point_work = FALSE;

static GOptionEntry entries[] = {
    {
        "socket", 's', 0, G_OPTION_ARG_FILENAME, &opt_socket_path,
        "Path to the daemon's socket", "FILE"
    },
    {
        "profile", 'p', 0, G_OPTION_ARG_STRING, &opt_profile,
        "Start on a saved connection", "NAME"
    },
    {
        "host", 'H', 0, G_OPTION_ARG_STRING, &opt_host,
        "Start on a daemon at this address", "HOST"
    },
    {
        "port", 0, 0, G_OPTION_ARG_INT, &opt_port,
        "Port for --host (default 8792)", "PORT"
    },
    {
        "token", 0, 0, G_OPTION_ARG_STRING, &opt_token,
        "Bearer token for --host", "TOKEN"
    },
    {
        "open", 'o', 0, G_OPTION_ARG_STRING, &opt_open,
        "Open an agent's chat, a peer conversation or a group room "
        "(in the running window, if there is one)", "ROOM"
    },
    {
        "office", 0, 0, G_OPTION_ARG_NONE, &opt_office,
        "Open on the Office page: who is where, and the office drawn", NULL
    },
    {
        "settings", 0, 0, G_OPTION_ARG_STRING, &opt_settings,
        "Open Settings on a page (federation, devices, ...)", "PAGE"
    },
    {
        "point", 0, 0, G_OPTION_ARG_NONE, &opt_point,
        "Point and Chat: capture what the pointer is on and open the bubble "
        "(in the running client, if there is one)", NULL
    },
    {
        "point-agent", 0, 0, G_OPTION_ARG_STRING, &opt_point_agent,
        "With --point: ask this agent instead of the chief of staff", "ID"
    },
    {
        "point-work", 0, 0, G_OPTION_ARG_NONE, &opt_point_work,
        "With --point: Enter logs a work item (Ctrl+Enter asks)", NULL
    },
    {
        "version", 'V', 0, G_OPTION_ARG_NONE, &opt_version,
        "Print version information and exit", NULL
    },
    {
        "license", 0, 0, G_OPTION_ARG_NONE, &opt_license,
        "Print licensing information and exit", NULL
    },
    { NULL }
};

static const gchar *description_text =
    "\n"
    "Examples:\n"
    "  # Connect to the running daemon\n"
    "  clawtilla-gtk\n"
    "\n"
    "  # Connect to a daemon on a different socket\n"
    "  clawtilla-gtk --socket /run/user/1000/clawtilla/daemon.sock\n"
    "\n"
    "  # Start on a connection saved from the app's connection menu\n"
    "  clawtilla-gtk --profile workstation\n"
    "\n"
    "  # Start on a daemon reached over a tailnet\n"
    "  clawtilla-gtk --host 100.72.0.41 --token \"$(ssh box clawtilla "
    "daemon token)\"\n"
    "\n"
    "  # Open a conversation: an agent's chat, a group room, or a\n"
    "  # direct room between two agents.  `clawtilla:<room>` works too,\n"
    "  # which is what an org-mode link hands over\n"
    "  clawtilla-gtk --open chief\n"
    "  clawtilla-gtk --open standup\n"
    "  clawtilla-gtk --office\n"
    "  clawtilla-gtk --open clawtilla:dm:chief:lead\n"
    "\n"
    "  # Settings, open on the linked fleets\n"
    "  clawtilla-gtk --settings federation\n"
    "\n"
    "  # Point and Chat: what the pointer is on, asked of the chief\n"
    "  # (`clawtilla point` does this and is what a desktop shortcut runs)\n"
    "  clawtilla-gtk --point\n"
    "  clawtilla-gtk --point --point-agent scout --point-work\n"
    "\n"
    "--open goes to the window that is already running when there is\n"
    "one (the app is single-instance), and a name the daemon does not\n"
    "know is reported in the window rather than opened.\n"
    "\n"
    "A local daemon is started with `clawtillad --foreground`, or by the\n"
    "systemd --user service. It does not have to be running: the window\n"
    "opens either way, keeps trying, and the connection menu left of the\n"
    "app title switches to any daemon saved with `clawtilla remote add`.\n";

/*
 * A client for @connection, connected or trying to be.
 *
 * Reconnection is on: the daemon restarts whenever its configuration
 * changes, and a desktop client that gave up on the first drop would
 * sit there showing a fleet that had moved on.
 *
 * The subscription is asked for either way.  It is an intent the client
 * remembers, so a window that came up before its daemon is subscribed
 * the moment the daemon appears -- rather than reconnecting to a live
 * socket and receiving nothing for ever.
 */
static ClawtClient *
open_client(ClawtConnection *connection)
{
    ClawtClient *client = clawt_connection_create_client(connection);
    g_autoptr(GError) error = NULL;

    clawt_client_set_auto_reconnect(client, TRUE);

    /* saying hello waits like any request, with the other windows alive */
    clawt_gtk_wait_begin(client);

    if (!clawt_client_connect(client, &error)) {
        g_printerr("clawtilla-gtk: %s\n", error->message);
        clawt_client_start_reconnecting(client);
    }

    clawt_client_subscribe(client, 0, NULL, NULL);
    clawt_gtk_wait_end(client);

    return client;
}

static void
on_activate(AdwApplication *app, gpointer user_data)
{
    static gboolean started = FALSE;
    /* where the window last used is, or what the client was started on */
    g_autoptr(ClawtConnection) connection = clawt_connection_copy(
        g_object_get_data(G_OBJECT(app), "connection"));
    g_autoptr(ClawtClient) client = NULL;
    ClawtWindow *window;
    gboolean first;

    /*
     * A connection for each window.  They used to share the startup one,
     * and choosing another daemon in one window closed it under the
     * others, which went on looking connected and sent nothing.
     */
    /* noted before anything waits: a second activation may come in then */
    first = !started;
    started = TRUE;
    client = first ? g_object_ref(CLAWT_CLIENT(user_data))
                   : open_client(connection);

    window = clawt_window_new(app, client, connection);
    if (first)
        clawt_window_set_remembered(
            window, GPOINTER_TO_INT(g_object_get_data(
                        G_OBJECT(app), "connection-remembered")));
    gtk_window_present(GTK_WINDOW(window));

    /*
     * What choosing the connection had to say (a remembered profile
     * since deleted), once, in the first window: taken, so a second
     * activation does not repeat yesterday's news.
     */
    {
        g_autofree gchar *notice =
            g_object_steal_data(G_OBJECT(app), "connection-notice");

        if (notice != NULL)
            clawt_window_toast(window, notice);
    }

    /*
     * This process's own --open, once there is a window to open it in.
     * Taken, so a second activation (another invocation with no
     * --open) does not reopen it over whatever is on screen by then.
     */
    if (opt_open != NULL) {
        g_autofree gchar *target = g_steal_pointer(&opt_open);

        clawt_window_open_target(window, target);
    }

    /* --office: straight to the Office page, once, like --open */
    if (opt_office) {
        opt_office = FALSE;
        clawt_gtk_show_page(window, CLAWT_PAGE_OFFICE);
    }

    /* --settings PAGE: Settings, open on that page, once */
    if (opt_settings != NULL) {
        g_autofree gchar *page = g_steal_pointer(&opt_settings);

        clawt_gtk_open_settings(window, page);
    }
}

/*
 * Opens @target in the newest window, the one somebody last used; with
 * no window yet (activate has not run) the target waits for it.
 */
static void
open_in_app(GtkApplication *app, const gchar *target)
{
    ClawtWindow *window = clawt_window_get_active(app);

    if (window == NULL) {
        g_free(opt_open);
        opt_open = g_strdup(target);
        g_application_activate(G_APPLICATION(app));
        return;
    }

    clawt_window_open_target(window, target);
}

/*
 * Every invocation's command line, run in the primary instance.
 *
 * This process's own arrives with its options already parsed by main()
 * (it is handed argv[0] alone), so it simply activates.  Another
 * invocation's arrives whole: a `--open` in it opens in the window
 * already on screen, and anything else opens a window as a second
 * `clawtilla-gtk` always has.  Only `--open` is read here; the rest
 * were checked in the process that typed them.
 */
static gint
on_command_line(GApplication *app, GApplicationCommandLine *cmdline,
                gpointer user_data)
{
    g_autofree gchar *target = NULL;
    g_auto(GStrv) argv = NULL;

    (void)user_data;

    if (!g_application_command_line_get_is_remote(cmdline)) {
        /*
         * --point on a client that was not running: the bubble, and no
         * main window -- it was started to answer a key, not to be
         * looked at.  Held until the bubble is up, which then keeps the
         * application alive as long as it is open.
         */
        if (opt_point) {
            clawt_gtk_point_open(app, opt_point_agent,
                                 opt_point_work ? CLAWT_POINT_MODE_WORK
                                                : CLAWT_POINT_MODE_ASK);
            return EXIT_SUCCESS;
        }
        g_application_activate(app);
        return EXIT_SUCCESS;
    }

    argv = g_application_command_line_get_arguments(cmdline, NULL);
    target = clawt_open_target_from_argv((const gchar * const *)argv);

    if (target == NULL) {
        g_application_activate(app);
        return EXIT_SUCCESS;
    }

    open_in_app(GTK_APPLICATION(app), target);

    return EXIT_SUCCESS;
}

int
main(int argc, char *argv[])
{
    g_autoptr(GOptionContext) context = NULL;
    g_autoptr(AdwApplication) app = NULL;
    g_autoptr(ClawtClient) client = NULL;
    g_autoptr(ClawtConnection) connection = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *notice = NULL;
    gboolean from_last = FALSE;
    gint status;

    /*
     * A write into a child's pipe after the child has gone must fail
     * with EPIPE, not kill the window: the Office page writes control
     * lines to clawtilla-office's stdin (gtk-office-view.c), and a
     * renderer that crashed with a line in flight would otherwise take
     * clawtilla-gtk with it.  on_control_written() already treats the
     * EPIPE as the child on its way out.
     *
     * GLib happens to do this too -- initialising the GSubprocess or
     * GSocket class sets SIGPIPE to ignored (seen on GLib 2.88) -- but
     * that is a side effect of which class some code touched first, and
     * nothing here should depend on it.  So it is said outright, before
     * anything runs.
     */
    signal(SIGPIPE, SIG_IGN);

    context = g_option_context_new("- the clawtilla desktop client");
    g_option_context_add_main_entries(context, entries, NULL);
    g_option_context_set_description(context, description_text);

    if (!g_option_context_parse(context, &argc, &argv, &error)) {
        g_printerr("clawtilla-gtk: %s\n", error->message);
        return EXIT_FAILURE;
    }

    /* 0 is not given; anything else out of range was cut to 16 bits. */
    if (opt_port < 0 || opt_port > G_MAXUINT16) {
        g_printerr("clawtilla-gtk: --port must be between 1 and 65535\n");
        return EXIT_FAILURE;
    }

    if (opt_version) {
        g_print("clawtilla-gtk %s (%s)\n", CLAWT_VERSION_STRING,
                CLAWT_GIT_SHA);
        return EXIT_SUCCESS;
    }

    if (opt_license) {
        g_print(
            "clawtilla-gtk - the clawtilla desktop client\n"
            "Copyright (C) 2026\n"
            "\n"
            "This program is free software: you can redistribute it and/or\n"
            "modify it under the terms of the GNU Affero General Public\n"
            "License as published by the Free Software Foundation, either\n"
            "version 3 of the License, or (at your option) any later\n"
            "version.\n"
            "\n"
            "This program is distributed in the hope that it will be\n"
            "useful, but WITHOUT ANY WARRANTY; without even the implied\n"
            "warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR\n"
            "PURPOSE.  See the GNU Affero General Public License for more\n"
            "details.\n"
            "\n"
            "You should have received a copy of the GNU Affero General\n"
            "Public License along with this program.  If not, see\n"
            "<https://www.gnu.org/licenses/>.\n");
        return EXIT_SUCCESS;
    }

    /*
     * The spelling is checked here, where the person who typed it is
     * looking, so only a well-formed target is ever forwarded; whether
     * the room exists needs the daemon and is the window's to say.
     */
    if (opt_open != NULL) {
        g_autofree gchar *target = clawt_open_target_normalize(opt_open,
                                                               &error);

        if (target == NULL) {
            g_printerr("clawtilla-gtk: --open %s: %s\n", opt_open,
                       error->message);
            return EXIT_FAILURE;
        }

        g_free(opt_open);
        opt_open = g_steal_pointer(&target);
    }

    app = adw_application_new("org.clawtilla.Gtk",
                              G_APPLICATION_HANDLES_COMMAND_LINE);
    g_signal_connect(app, "command-line", G_CALLBACK(on_command_line), NULL);

    /*
     * One window answers links.  Registered before anything connects,
     * so a second `clawtilla-gtk --open` hands its target to the first
     * over D-Bus and exits without opening a daemon connection of its
     * own -- which is what makes an org link click land in the window
     * already on screen rather than in a new one.  A registration that
     * fails (no session bus) is not fatal: the process carries on as
     * its own primary instance.
     */
    if (!g_application_register(G_APPLICATION(app), NULL, &error)) {
        g_printerr("clawtilla-gtk: %s\n", error->message);
        g_clear_error(&error);
    } else if (opt_point &&
               g_application_get_is_remote(G_APPLICATION(app))) {
        /*
         * --point with a client already running: its app.point, over the
         * session bus, and out.  The action carries the agent and the
         * mode, never a token -- the running client holds the
         * connection.  Flushed, because exiting with the message still
         * queued would send nothing.
         */
        g_action_group_activate_action(
            G_ACTION_GROUP(app), "point",
            g_variant_new("(ss)", opt_point_agent != NULL ? opt_point_agent
                                                          : "",
                          opt_point_work ? "work" : "ask"));
        g_dbus_connection_flush_sync(
            g_application_get_dbus_connection(G_APPLICATION(app)), NULL,
            NULL);
        return EXIT_SUCCESS;
    } else if (opt_open != NULL &&
               g_application_get_is_remote(G_APPLICATION(app))) {
        /*
         * Through g_application_run(), which sends the command line,
         * waits for the primary to answer it and takes the bus
         * registration down afterwards -- the last of which a bare
         * D-Bus call followed by an exit does not.
         */
        gchar *forward[] = { argv[0], (gchar *)"--open", opt_open, NULL };

        status = g_application_run(G_APPLICATION(app), 3, forward);
        g_clear_pointer(&opt_open, g_free);
        return status;
    }

    /*
     * Which daemon to open on: --host, then --profile, then --socket,
     * then the one this client was last switched to, then the local
     * socket.  A laptop with no fleet of its own starts straight on the
     * workstation it was using, rather than on "the daemon is not
     * running" for a daemon it was never asking about.
     */
    connection = clawt_connection_choose(
        opt_host, opt_port > 0 ? (guint16)opt_port : 0, opt_token,
        opt_profile, opt_socket_path, NULL, NULL, TRUE, &from_last,
        &notice, &error);

    if (connection == NULL) {
        g_printerr("clawtilla-gtk: %s\n", error->message);
        return EXIT_FAILURE;
    }

    /*
     * A daemon that is not there is not a reason to refuse to start.
     *
     * This used to put up a status page saying "the daemon is not
     * running" and nothing else -- no connection menu, no way to reach
     * any of the machines in connections.yaml, on the one screen where
     * somebody most needs them.  A laptop with no fleet of its own could
     * therefore not open a workstation's fleet at all unless it named it
     * on the command line, which is exactly backwards: the local daemon
     * is the connection least likely to matter to a client whose whole
     * point is reaching daemons elsewhere.
     *
     * So the window opens either way.  It says what happened in its own
     * banner, offers the connection menu, and keeps trying in the
     * background -- which also means a person who starts clawtillad a
     * moment later finds the window has filled itself in rather than
     * having to close it and open it again.
     *
     * The failure is still reported on stderr.  Somebody who typed
     * --host and got the wrong port wants to see the reason without
     * hunting for it in a banner.
     */
    client = open_client(connection);

    /*
     * Kept on the application for the same reason the failure message is:
     * activate runs after this scope ends.
     */
    g_object_set_data_full(G_OBJECT(app), "connection",
                           clawt_connection_copy(connection),
                           (GDestroyNotify)clawt_connection_free);

    /*
     * Whether it came from memory, and anything choosing it had to say:
     * both for the window, which is what can draw them (on_activate()).
     */
    g_object_set_data(G_OBJECT(app), "connection-remembered",
                      GINT_TO_POINTER(from_last));

    if (notice != NULL) {
        g_printerr("clawtilla-gtk: %s\n", notice);
        g_object_set_data_full(G_OBJECT(app), "connection-notice",
                               g_steal_pointer(&notice), g_free);
    }

    g_signal_connect(app, "activate", G_CALLBACK(on_activate), client);

    /* Point and Chat: app.point (what `clawtilla point` activates) and
       the key, asked of the GlobalShortcuts portal once per run. */
    clawt_gtk_point_install(GTK_APPLICATION(app), client);
    clawt_gtk_point_bind_key(GTK_APPLICATION(app));

    status = g_application_run(G_APPLICATION(app), 1, argv);

    /*
     * The windows published which daemon they were on
     * (clawt_connection_current_save()); a clean exit takes that back, so
     * a `clawtilla-office` started afterwards does not follow a window
     * that is gone.  A crash leaves the file, and readers skip it because
     * this pid is no longer alive.
     */
    (void)clawt_connection_current_save(NULL, NULL, NULL);

    return status;
}
