/*
 * main.c - clawtillad, the clawtilla daemon
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Deliberately thin.  Everything the daemon does lives in libclawt behind
 * ClawtDaemon, so that an in-process host -- cmacs, most immediately -- can
 * get the identical daemon by calling clawt_daemon_new() and owning the main
 * loop itself, without a socket or a second process in the way.
 *
 * The rule this file exists to preserve: clients hold no transports.  Every
 * agent process, every credential and every socket belongs to the daemon.
 */

#include <clawtilla.h>

#include <glib-unix.h>

#include <stdlib.h>
#include <string.h>

#include "clawt-log-queue.h"
#include "clawt-descriptors.h"

static gboolean opt_foreground = FALSE;
static gboolean opt_version = FALSE;
static gchar   *opt_config_path = NULL;
static gboolean opt_no_bind = FALSE;
static gchar  **opt_bind = NULL;

static GOptionEntry entries[] = {
    {
        "config", 'c', 0, G_OPTION_ARG_FILENAME, &opt_config_path,
        "Path to the clawtilla configuration YAML", "FILE"
    },
    {
        "foreground", 'f', 0, G_OPTION_ARG_NONE, &opt_foreground,
        "Stay in the foreground and log to stderr", NULL
    },
    {
        "bind", 'b', 0, G_OPTION_ARG_STRING_ARRAY, &opt_bind,
        "Listen on this address instead of the configured ones; "
        "repeatable", "IP[:PORT]"
    },
    {
        "no-bind", 0, 0, G_OPTION_ARG_NONE, &opt_no_bind,
        "Do not listen on the network at all; the unix socket only", NULL
    },
    {
        "version", 'V', 0, G_OPTION_ARG_NONE, &opt_version,
        "Print version information and exit", NULL
    },
    { NULL }
};

static const gchar *examples_text =
    "\n"
    "Examples:\n"
    "  # Run in the foreground with the default config\n"
    "  clawtillad --foreground\n"
    "\n"
    "  # Run against an explicit config\n"
    "  clawtillad -c ~/.clawtilla/config.yaml\n"
    "\n"
    "  # Keep the fleet entirely local\n"
    "  clawtillad --no-bind\n"
    "\n"
    "  # Listen somewhere specific instead\n"
    "  clawtillad --bind 127.0.0.1:8792\n"
    "  clawtillad --bind 10.0.0.5:9000 --bind '[fd7a:115c:a1e0::1]:9000'\n"
    "\n"
    "  # Install as a user service\n"
    "  clawtilla --generate-systemd-service > ~/.config/systemd/user/clawtilla.service\n"
    "  systemctl --user enable --now clawtilla\n"
    "\n";

/*
 * The config path, found before the options are parsed.
 *
 * --help is answered by GOption during the parse, so the defaults shown
 * in it have to be worked out before that -- and what they are depends on
 * which config is in play. A small scan of argv rather than a second
 * option pass, because this only needs one answer and getting it wrong
 * costs a line of help text rather than a wrong config being loaded: the
 * real parse still decides what the daemon runs against.
 */
static const gchar *
peek_config_path(int argc, char *argv[])
{
    gint i;

    for (i = 1; i < argc; i++) {
        if (g_strcmp0(argv[i], "--") == 0)
            break;

        if ((g_strcmp0(argv[i], "-c") == 0 ||
             g_strcmp0(argv[i], "--config") == 0) && i + 1 < argc)
            return argv[i + 1];

        if (g_str_has_prefix(argv[i], "--config="))
            return argv[i] + strlen("--config=");
    }

    return NULL;
}

/*
 * What this machine would listen on if nothing on the command line said
 * otherwise -- with the real address and the real port in it.
 *
 * "the tailnet address" in help text is not something a person can check
 * against `ss -ltn`, and the whole reason for --bind and --no-bind is
 * that somebody wanted to know, and change, exactly this.
 */
static gchar *
describe_defaults(int argc, char *argv[])
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *tailnet = NULL;
    g_autofree gchar *socket_path = NULL;
    GString *out = g_string_new(examples_text);
    gint64 port = CLAWT_DEFAULT_TCP_PORT;
    gboolean tcp = FALSE;
    gboolean tailscale = TRUE;

    config = clawt_config_load(peek_config_path(argc, argv), &error);

    if (config != NULL) {
        port = clawt_config_get_int(config, "daemon.tcp_port");
        tcp = clawt_config_get_boolean(config, "daemon.tcp_enabled");
        tailscale = clawt_config_get_boolean(config, "daemon.tailscale");
        socket_path = clawt_config_get_path_value(config, "daemon.socket");
    }

    if (tailscale)
        tailnet = clawt_tailscale_find_address();

    g_string_append(out, "Listening, with no --bind:\n\n");

    g_string_append_printf(out, "  unix     %s\n",
                           socket_path != NULL
                               ? socket_path
                               : "$XDG_RUNTIME_DIR/clawtilla/daemon.sock");

    if (!tailscale)
        g_string_append(out,
                        "  tailnet  off (daemon.tailscale: false)\n");
    else if (tailnet != NULL)
        g_string_append_printf(out,
                               "  tailnet  %s:%" G_GINT64_FORMAT
                               "  (daemon.tailscale: true)\n",
                               tailnet, port);
    else
        g_string_append(out,
                        "  tailnet  on, but this machine has no tailnet "
                        "address\n");

    if (tcp) {
        const gchar *address = clawt_config_get_string(config,
                                                        "daemon.tcp_address");

        g_string_append_printf(out, "  tcp      %s:%" G_GINT64_FORMAT
                               "  (daemon.tcp_enabled: true)\n",
                               address != NULL ? address : "127.0.0.1", port);
    } else {
        g_string_append(out, "  tcp      off (daemon.tcp_enabled: false)\n");
    }

    g_string_append(out,
        "\n"
        "--bind replaces all of the network addresses above; it never adds\n"
        "to them, so a daemon told where to listen is not also listening\n"
        "somewhere it was not asked to. The port defaults to "
        "daemon.tcp_port.\n"
        "An address given here must bind: unlike the tailnet address, which\n"
        "clawtilla chose and will warn about, one you named is an error.\n"
        "\n"
        "--no-bind removes them and keeps the unix socket, which is how the\n"
        "daemon is reached from this machine either way.\n"
        "\n"
        "A network listener always requires a token, generated into\n"
        "<state_dir>/tcp-token if daemon.token_file names nothing.\n"
        "`clawtilla daemon token` prints it.\n"
        "\n"
        "Configuration is read from the path given with -c, otherwise from\n"
        "~/.clawtilla/config.yaml.\n");

    return g_string_free(out, FALSE);
}

/*
 * SIGTERM asks for a clean stop that does not cut the turns in flight
 * (VENTURE #230): the fleet is held and the daemon stops once nothing is
 * running, or after orchestration.restart_drain_seconds.  That is what
 * `systemctl --user restart clawtilla` sends, so every restart and
 * upgrade drains.  A second SIGTERM stops at once -- the handler stays
 * installed for it -- and so does SIGINT, which is somebody at a
 * terminal pressing Ctrl-C and not wanting to wait two minutes.
 *
 * Either way it is a clean stop rather than dying where we stand:
 * agents get stopped, transcripts get flushed and the sockets get
 * removed, so the next start does not have to clear up after this one.
 */
static gboolean
on_term_signal(gpointer user_data)
{
    ClawtDaemon *daemon = CLAWT_DAEMON(user_data);

    if (clawt_daemon_is_draining(daemon))
        g_message("clawtillad: SIGTERM again; stopping now");
    else
        g_message("clawtillad: SIGTERM; draining running turns before "
                  "stopping");

    clawt_daemon_request_stop(daemon, FALSE);

    return G_SOURCE_CONTINUE;
}

static gboolean
on_interrupt_signal(gpointer user_data)
{
    g_message("clawtillad: SIGINT; stopping now");
    clawt_daemon_request_stop(CLAWT_DAEMON(user_data), TRUE);

    return G_SOURCE_REMOVE;
}

/* SIGHUP re-reads the configuration, as a service is expected to. */
static gboolean
on_reload_signal(gpointer user_data)
{
    g_autoptr(GError) error = NULL;

    if (!clawt_daemon_reload(CLAWT_DAEMON(user_data), &error))
        g_warning("clawtillad: reload failed, keeping the old config: %s",
                  error->message);
    else
        g_info("clawtillad: configuration reloaded");

    return G_SOURCE_CONTINUE;
}

/* ── Logging ─────────────────────────────────────────────────────── */

static ClawtLogLevel log_ceiling = CLAWT_LOG_INFO;

/*
 * Where every line goes once it has passed the ceiling: a queue with a
 * thread of its own, which hands it to GLib's default writer (VENTURE
 * #720).  That writer is journald's blocking sendmsg() under systemd,
 * and a journal that had fallen twenty minutes behind stopped the
 * daemon's loop at every g_warning() on it -- hellos and status went
 * unanswered for as long as journald was behind.
 */
static ClawtLogQueue *log_queue = NULL;

/* How long a stopping daemon waits for its last lines to be written. */
#define LOG_EXIT_FLUSH_USEC (2 * G_USEC_PER_SEC)

/*
 * Everything at or above the configured level, and nothing below.
 *
 * GLib's own default already drops G_LOG_LEVEL_DEBUG unless
 * G_MESSAGES_DEBUG names the domain, so `debug` here is what turns ours
 * on -- and the three levels below it are what `warning` and `error`
 * turn off, which the default cannot do at all.
 */
static GLogWriterOutput
daemon_log_writer(GLogLevelFlags log_level, const GLogField *fields,
                  gsize n_fields, gpointer user_data)
{
    (void)user_data;

    /*
     * The comparison itself is clawt_log_level_permits(), in the
     * library, because it is a rule rather than a decision about this
     * binary -- and because a bitmask whose lower values are the more
     * severe ones is easy to invert and impossible to notice inverted.
     */
    if (!clawt_log_level_permits(log_ceiling, log_level))
        return G_LOG_WRITER_HANDLED;

    /*
     * What GLib's own writer would throw away (debug and info without
     * G_MESSAGES_DEBUG naming the domain) is thrown away here, before it
     * is copied into the queue and takes a slot a warning may need.
     */
    if (log_queue != NULL) {
        const gchar *domain = NULL;
        gsize i;

        for (i = 0; i < n_fields; i++) {
            if (g_strcmp0(fields[i].key, "GLIB_DOMAIN") == 0 &&
                fields[i].length < 0) {
                domain = fields[i].value;
                break;
            }
        }
        if (g_log_writer_default_would_drop(log_level, domain))
            return G_LOG_WRITER_HANDLED;

        return clawt_log_queue_write(log_level, fields, n_fields, log_queue);
    }

    return g_log_writer_default(log_level, fields, n_fields, NULL);
}

/* The queue's sink, on its thread: GLib's writer, journald or stderr. */
static GLogWriterOutput
daemon_log_sink(GLogLevelFlags log_level, const GLogField *fields,
                gsize n_fields, gpointer user_data)
{
    (void)user_data;

    return g_log_writer_default(log_level, fields, n_fields, NULL);
}

/*
 * Reads daemon.log_level and installs the writer above.
 *
 * Loaded separately from clawt_daemon_new()'s own load, because the
 * level has to be in force before the daemon starts saying anything --
 * including whatever it says about the configuration itself.
 */
static void
install_log_writer(const gchar *config_path)
{
    g_autoptr(ClawtConfig) config = NULL;
    const gchar *level;

    /*
     * The queue first, and whatever the configuration says: a daemon
     * whose config does not load still logs why on the way out, and
     * that line should not wait on the journal either.
     */
    log_queue = clawt_log_queue_new(daemon_log_sink, NULL, 0);
    g_log_set_writer_func(daemon_log_writer, NULL, NULL);

    config = clawt_config_load(config_path, NULL);

    if (config == NULL)
        return;

    level = clawt_config_get_string(config, "daemon.log_level");

    /*
     * Resolved through the enum the schema already names, rather than a
     * chain of g_strcmp0() against spelled-out nicks: a hand-written
     * copy of an option's values is the one thing this codebase has
     * watched drift every time.
     *
     * A value the type does not have keeps the documented default
     * rather than becoming 0, which here is `error` -- a real member,
     * so a typo would otherwise have quietened the daemon to almost
     * nothing while looking like a working configuration.
     *
     * It says nothing when that happens, because the loader has already
     * said it better: it names the key, the bad value, the default it
     * fell back to *and* the list of what would have worked.  A second
     * warning about one typo reads as two problems.
     */
    if (level != NULL) {
        gint resolved = 0;

        if (clawt_enum_from_nick(CLAWT_TYPE_LOG_LEVEL, level, &resolved))
            log_ceiling = (ClawtLogLevel)resolved;
    }
}

int
main(int argc, char *argv[])
{
    g_autoptr(GOptionContext) context = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtDaemon) daemon = NULL;
    g_autofree gchar *description = describe_defaults(argc, argv);
    gint status;

    context = g_option_context_new("- the clawtilla agent orchestration daemon");
    g_option_context_add_main_entries(context, entries, NULL);
    g_option_context_set_description(context, description);

    if (!g_option_context_parse(context, &argc, &argv, &error)) {
        g_printerr("clawtillad: %s\n", error->message);
        return EXIT_FAILURE;
    }

    if (opt_version) {
        g_print("clawtillad %d.%d.%d (%s)\n",
                CLAWT_VERSION_MAJOR, CLAWT_VERSION_MINOR, CLAWT_VERSION_MICRO,
                CLAWT_GIT_SHA);
        return EXIT_SUCCESS;
    }

    /*
     * Contradictory, and silently picking one would mean a daemon
     * listening on an address the person had also just asked it not to.
     */
    if (opt_no_bind && opt_bind != NULL) {
        g_printerr("clawtillad: --no-bind and --bind contradict each "
                   "other\n");
        return EXIT_FAILURE;
    }

    /*
     * `daemon.log_level`, which nothing read.
     *
     * The key was parsed, saved, echoed back and used by no code at all:
     * setting it to `debug` changed nothing, and there was no warning
     * because it is not flagged inert either.  An operator whose agent
     * will not connect turns it up, restarts, and gets exactly the same
     * output.
     *
     * The writer is installed here rather than in the library because it
     * is process-global: a host that embeds ClawtDaemon owns its own
     * logging and would not thank us for replacing it, which is the same
     * reason signal handling lives in this file.
     */
    install_log_writer(opt_config_path);

    /*
     * Every connection, agent pipe and store is a descriptor, and the
     * usual 1024 is a few dozen agents.  Here and not in the library: it
     * is the whole process's, which an embedder owns.
     */
    g_debug("up to %u open files", clawt_descriptors_raise());

    /*
     * This installation's bin directory, read once before the loop runs
     * (VENTURE #220): the daemon's own executable's directory, else the
     * one the build installs to.  Children get it on their PATH, and
     * CLAWTILLA_BIN names its clawtilla.
     */
    {
        g_autofree gchar *self_exe = g_file_read_link("/proc/self/exe", NULL);
        g_autofree gchar *bindir = self_exe != NULL
            ? g_path_get_dirname(self_exe) : NULL;

#ifdef CLAWT_BINDIR
        if (bindir == NULL)
            bindir = g_strdup(CLAWT_BINDIR);
#endif
        clawt_set_own_bindir(bindir);
    }

    daemon = clawt_daemon_new(opt_config_path, NULL);

    /*
     * Applied before start, and the address is parsed here rather than
     * carried as text: `--bind nonsense` is refused while the person is
     * still looking at the command line, not after the state directory
     * and every agent workspace have been written.
     */
    if (opt_no_bind || opt_bind != NULL) {
        if (!clawt_daemon_set_bind_addresses(
                daemon, (const gchar *const *)opt_bind, &error)) {
            g_printerr("clawtillad: --bind: %s\n", error->message);
            return EXIT_FAILURE;
        }
    }

    /*
     * Signals are handled here rather than in the library, because a host
     * that embeds ClawtDaemon owns its own signal handling and would not
     * thank us for installing ours behind its back.
     */
    g_unix_signal_add(SIGINT, on_interrupt_signal, daemon);
    g_unix_signal_add(SIGTERM, on_term_signal, daemon);
    g_unix_signal_add(SIGHUP, on_reload_signal, daemon);

    if (!opt_foreground) {
        /*
         * There is no fork-and-detach here on purpose.  This runs under
         * systemd --user as a Type=notify service, which wants the process
         * in the foreground; daemonising ourselves would make systemd
         * think the service exited immediately.  The flag is accepted so
         * that scripts written against it keep working, and says so.
         */
        g_info("clawtillad: running in the foreground; --foreground is the "
               "only supported mode under systemd");
    }

    status = clawt_daemon_run(daemon);

    /*
     * The last lines -- the stop's own -- written before the process
     * goes, but not waited on for ever: a journal that is not reading is
     * the reason they were queued, and systemd aborts a stop that takes
     * too long.  The queue itself is left to the exit.  Nothing is
     * said when the wait runs out: stderr is journald's socket too under
     * systemd, and a line about the journal being stuck would block on
     * the journal being stuck.
     */
    if (log_queue != NULL)
        (void)clawt_log_queue_flush(log_queue, LOG_EXIT_FLUSH_USEC);

    return status;
}
