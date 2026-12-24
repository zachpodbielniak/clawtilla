/*
 * clawt-agent-db.h - Reading a database an agent can write
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Not scanned and not installed.
 *
 * libreclaw runs inside the agent's box and owns `sessions/libreclaw.db`
 * there; the daemon reads it for what each turn cost.  SQLite's own file
 * layer is wrong for that in two ways.  It opens names, so a link was
 * followed; and it maps the `-shm` file beside a WAL database into the
 * reader, where a file made shorter by anybody who can write it is a
 * SIGBUS -- not an error the reader can return, but the end of the
 * daemon and with it of every agent (VENTURE #1022).
 *
 * So the daemon opens such a database through a file layer of its own.
 * Every file is opened as clawt-beneath.h opens one.  Nothing is mapped:
 * the index of the WAL is built in private memory from the WAL itself,
 * which SQLite does by itself when the shared one cannot be used.  The
 * locks that keep a checkpoint away while it reads are taken on the same
 * bytes SQLite takes them on, so libreclaw sees an ordinary reader.
 *
 * A child process would have been the other way.  It costs a fork per
 * drain, on a path every answered message takes, and still has to be
 * told what a link is; here the mapping that could fail is not made.
 */

#pragma once

#include <glib.h>
#include <sqlite3.h>

G_BEGIN_DECLS

/*
 * clawt_agent_db_open:
 * @db_path: `<agent state dir>/sessions/libreclaw.db`, or one in a
 *   `sessions.reset-<when>` directory
 * @writable: whether it is to be changed; it is then held exclusively
 *   from the first access, and refused while a libreclaw has it open
 * @error: (out) (optional): return location for a #GError
 *
 * Opens an agent's database, never creating it.  Close it with
 * clawt_agent_db_close().
 *
 * Returns: (nullable): the connection, or %NULL -- with @error unset when
 *   there is no such file, which is an agent with no history
 */
sqlite3 *clawt_agent_db_open(const gchar  *db_path,
                             gboolean      writable,
                             GError      **error);

void clawt_agent_db_close(sqlite3 *db);

/*
 * clawt_agent_db_read_usage:
 * @db_path: as for clawt_agent_db_open()
 * @since: Unix seconds; rows recorded before it are left out, 0 for all
 * @error: (out) (optional): return location for a #GError
 *
 * What lc_database_query_token_usage() answers, newest first, without
 * creating or changing anything.  A file with no such table has no rows.
 *
 * Returns: (transfer full) (nullable) (element-type LcDbTokenUsage): the
 *   rows, or %NULL -- with @error unset when there is no such file
 */
GPtrArray *clawt_agent_db_read_usage(const gchar  *db_path,
                                     gint64        since,
                                     GError      **error);

/*
 * clawt_agent_db_last_turn:
 * @db_path: as for clawt_agent_db_open()
 * @last: (out): when its newest turn was recorded, in Unix seconds; 0 for
 *   no such file, no such table or no turn
 * @error: (out) (optional): return location for a #GError
 *
 * One row, whatever the history holds.
 *
 * Returns: %FALSE when the file is there and could not be read
 */
gboolean clawt_agent_db_last_turn(const gchar  *db_path,
                                  gint64       *last,
                                  GError      **error);

/*
 * clawt_agent_db_set_in_process:
 * @db_path: a database
 * @in_process: whether a libreclaw inside this process has it open
 *
 * An embedded agent's libreclaw shares this process, and closing any
 * descriptor of a file drops every POSIX lock the process holds on it.
 * SQLite's own file layer knows that and defers the close; this one
 * cannot see the other connection.  So a database an embedded agent has
 * open is read with SQLite's own layer.  Such an agent is not confined
 * (embedded with `runtime.confine: bwrap` is refused).
 */
void clawt_agent_db_set_in_process(const gchar *db_path,
                                   gboolean     in_process);

G_END_DECLS
