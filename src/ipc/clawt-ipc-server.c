/*
 * clawt-ipc-server.c - Where clients connect
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "ipc/clawt-ipc-server.h"
#include "ipc/clawt-ipc-proto.h"
#include "clawt-line-reader.h"
#include "clawt-descriptors.h"

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

/*
 * How much a slow client may have queued before it is disconnected.
 *
 * A client that stops reading -- a paused GUI, a terminal scrolled and
 * suspended -- would otherwise grow the daemon's memory without bound
 * while looking healthy. Dropping it is recoverable; running the daemon
 * out of memory is not.
 */
/*
 * Comfortably above CLAWT_IPC_MAX_FRAME_BYTES, because a single legal
 * reply may be that large.  A cap below the largest permitted frame
 * disconnects a client that is reading perfectly well, and blames it for
 * not reading.
 */
#define MAX_PENDING_BYTES ((CLAWT_IPC_MAX_FRAME_BYTES * 2) + (1024 * 1024))

/*
 * How much is read from a socket at a time.
 *
 * A frame is assembled from as many of these as it takes, so this is a
 * syscall-sizing decision and not a limit on anything: the limit is
 * CLAWT_IPC_MAX_FRAME_BYTES, applied to the bytes held while looking
 * for a newline.
 */
#define CLAWT_IPC_READ_CHUNK_BYTES (64 * 1024)

/*
 * How long a write to a client may make no progress before the client
 * is dropped.
 *
 * The queue cap above bounds memory, not time: a federated fleet that
 * suspended mid-connection stops taking bytes, and the daemon then waits
 * for the cap -- and, before the close was made non-blocking, for the
 * kernel's retransmit timeout after it -- with the peer still listed as
 * connected.  Keepalive cannot help, because a connection with
 * unacknowledged data is not idle.  The same bound the client end has
 * (clawt_client_set_write_timeout()).
 */
#define WRITE_TIMEOUT_MS (30 * 1000)

/*
 * How long a network connection may stay without proving who it is --
 * control.hello with a token, device.redeem or fed.hello -- before it is
 * dropped, and how many may be in that state at once (VENTURE #766).
 *
 * The tailnet listener is on by default and a connection costs nothing
 * to open, so without either a peer could hold any number of them open
 * for ever, each allowed a frame's worth of buffer.  A real client says
 * hello in its first round trip; ten seconds is generous for a slow link
 * and short for a squatter.  A unix connection is authenticated by the
 * socket's permissions and is never counted.
 */
#define HELLO_TIMEOUT_MS (10 * 1000)
#define MAX_UNAUTHENTICATED_CLIENTS (64)

/*
 * How many connections one agent's own socket holds (VENTURE #1023).  Its
 * MCP server, a relay per connector and the CLI commands it runs are a
 * handful between them.
 */
#define AGENT_SOCKET_CLIENTS (64)

/*
 * Reference counted, because a pending async read outlives the client it
 * belongs to.
 *
 * A client that disconnects mid-read has its connection dropped from the
 * server's list immediately; the read then completes and hands the
 * callback a pointer to memory that has already gone.  The callback holds
 * a reference for exactly as long as the read is outstanding, so the
 * struct survives to be told the read failed.
 */
/*
 * One address the daemon listens on, and what happened to it.
 *
 * @optional means a bind failure is a warning rather than a refusal to
 * start -- the tailnet address is one, because it is a convenience the
 * daemon offers rather than an interface anyone named.  @bound records
 * what actually happened, so anything reporting where the daemon can be
 * reached says that rather than what was requested.
 */
typedef struct {
    gchar   *host;
    guint16  port;
    gboolean optional;
    gboolean bound;
} Listener;

typedef struct {
    gint              ref_count;
    ClawtIpcServer   *server;      /* unowned; NULL once closed */

    /*
     * This connection's number, never reused within a daemon's life.
     * Something that must reach one connection later -- remote view's
     * lease, which sends its calls to the client that offered it --
     * keeps this rather than a pointer, so a connection that closed
     * meanwhile is simply not found instead of being written into.
     */
    guint64           id;
    GSocketConnection *connection;
    GIOStream        *tls;         /* the TLS layer over a TCP connection, or NULL */
    GInputStream     *input;
    GOutputStream    *output;
    gboolean          subscribed;
    gboolean          authenticated;
    gboolean          closing;

    /* The owner token it presented, as counted by the server; 0: none. */
    guint             owner_token;

    /*
     * The paired device this connection authenticated as, or NULL for
     * the owner -- a unix client, or a network one that presented the
     * owner token.  Kept so revoking a device can find its sockets.
     */
    gchar            *device_id;

    /*
     * The agent whose own socket this connection came in on, or NULL for
     * a connection to the operator socket (or a network listener).
     *
     * Decided by which listener accepted the connection and nothing
     * else: the daemon made that socket for exactly one agent, and a
     * confined agent's box binds its own and no other.  Every request on
     * such a connection is put through the agent filter before anything
     * -- built-ins included -- sees it, so the operator's verbs are not
     * reachable from here at all.
     */
    gchar            *agent_id;

    /* On the read-only socket put in @agent_id's container. */
    gboolean          read_only;

    /*
     * The fleet this connection proved it is with `fed.hello`, or NULL.
     * A peer connection may send fed.* frames and nothing else, and is
     * never sent the event stream: it is another fleet, not a client.
     */
    gchar            *peer_fleet;

    /*
     * Its `fed.hello` is still being judged: the daemon records the
     * stamp's nonce before it believes it (VENTURE #938).  Until that is
     * answered it is served fed.* frames only, as if it had proved
     * itself, so nothing sent behind a hello is served as a client's.
     */
    gboolean          proving_fleet;
    GString          *pending;     /* queued outbound bytes, not yet sent */
    GBytes           *writing_bytes; /* the immutable buffer being written */
    gsize             write_offset;  /* how much of it has gone */
    gboolean          writing;

    /*
     * Closing, but only once what is queued has been written: set by
     * clawt_ipc_server_close_fleet(), whose fleet was usually just pushed
     * the revoke that is the reason for the close (VENTURE #363).  It is
     * read from and ignored, and sent nothing new; the write timer still
     * bounds a peer that has stopped reading.
     */
    gboolean          draining;

    /*
     * Armed for every write call and re-armed whenever one makes
     * progress, so the bound is on a peer taking nothing rather than on
     * the size of a frame.  Holds a reference to the client.
     */
    GSource          *write_timer;

    /*
     * Cancelled when the client is closed, so the read and the write in
     * flight complete at once instead of waiting on a socket nobody will
     * ever service again.
     */
    GCancellable     *io_cancel;

    /*
     * Dropped when it fires and the connection has still not said who it
     * is (HELLO_TIMEOUT_MS).  Holds a reference to the client.
     */
    GSource          *hello_timer;

    /*
     * Where this connection's reads, writes and timers run: the server's
     * own context, captured when it started (VENTURE #767).  An async
     * call attaches to whatever is thread-default when it is made, and a
     * write started from an event published by a clawt_timeout_add_seconds()
     * source -- which pushes nothing -- went to the global default, a
     * loop nobody runs in an embedded daemon: the write never finished,
     * the queue grew to the cap and the stall timer, attached the same
     * way, never fired.
     */
    GMainContext     *context;

    /* When it connected or last sent a frame (monotonic). */
    gint64            heard_at;

    /* Requests of its still to be answered later (ClawtIpcPending). */
    guint             owed;

    /*
     * What has arrived and is not yet a whole frame, bounded by
     * CLAWT_IPC_MAX_FRAME_BYTES.
     *
     * This used to be a GDataInputStream and its read_line_async(), and
     * the size limit was applied to the line once it had been read.
     * g_data_input_stream_read_line_async() grows its buffer until it
     * finds a newline -- doubling, without bound, whatever
     * g_buffered_input_stream_set_buffer_size() was set to -- so a peer
     * that wrote bytes and never a newline made the daemon allocate all
     * of them, and the refusal arrived only once it had.  Since
     * `daemon.tailscale` defaults to true the daemon binds a tailnet
     * address by default, and the token is checked on a *parsed frame*,
     * which is behind the allocation: no credential was needed.
     *
     * A ClawtLineReader now, which also remembers how far it has looked
     * for a newline: drain_inbound() rescanned the whole buffer from its
     * first byte after every 64 KiB read, so a frame just under the cap
     * cost the square of its read count before anybody had authenticated
     * (VENTURE #766).
     */
    ClawtLineReader  *inbound;
    guint8            chunk[CLAWT_IPC_READ_CHUNK_BYTES];
} Client;

/*
 * One agent's own socket: a listener of its own, so it can be closed
 * when that agent stops without touching anybody else's -- a
 * GSocketListener has no way to drop one address of several.
 */
typedef struct {
    ClawtIpcServer *server;     /* unowned: the server owns this */
    gchar          *agent_id;
    gchar          *path;
    GSocketService *service;
    gboolean        read_only;     /* its container's; see read_sockets */
    gboolean        warned_crowd;  /* once per crowd, as the server's */
} AgentSocket;

struct _ClawtIpcServer {
    GObject parent_instance;

    gchar          *socket_path;
    GSocketService *service;
    GPtrArray      *clients;      /* Client*, owned */

    /*
     * More than one, because a tailnet address is bound beside whatever
     * daemon.tcp_address says rather than instead of it: the two are
     * different decisions, and a machine on a tailnet usually wants the
     * tailnet address and nothing else.
     *
     * Each carries its own port.  A single shared port was a limitation
     * nobody had asked for and `clawtillad --bind` would have inherited:
     * the two addresses a person names on a command line have no reason
     * to agree about which port they are on.
     */
    GPtrArray *listeners;      /* Listener*, owned */
    gchar     *tcp_token;
    guint      token_serial;   /* moves when the owner token does */
    gchar     *tls_certificate;
    GTlsCertificate *tls_loaded;  /* read at start from the two paths */

    ClawtDeviceStore *devices;    /* owned, nullable */
    gchar     *tls_key;

    ClawtEventBus *bus;
    gulong         bus_handler;

    ClawtIpcHandler handler;
    gpointer        handler_data;

    ClawtIpcFederationHandler fed_handler;
    gpointer                  fed_handler_data;

    ClawtIpcMediaHandler media_handler;
    gpointer             media_handler_data;
    GDestroyNotify  handler_destroy;

    /*
     * Each agent's own socket (agent id -> AgentSocket, owned), and what
     * decides which of its requests are served.  Without a filter an
     * agent socket serves nothing: failing closed is the point of it.
     */
    GHashTable          *agent_sockets;
    /*
     * Agent id to the AgentSocket its container reads from (VENTURE
     * #1042).  Not the same table: an agent can have both, and closing
     * one leaves the other.
     */
    GHashTable          *read_sockets;
    gboolean             filtering_read_only;  /* while the filter runs */

    ClawtIpcAgentFilter  agent_filter;
    gpointer             agent_filter_data;
    GDestroyNotify       agent_filter_destroy;

    /* AGENT_SOCKET_CLIENTS, unless set. */
    guint                max_agent_clients;

    /* WRITE_TIMEOUT_MS unless a test asked for less. */
    guint                write_timeout_ms;

    /* HELLO_TIMEOUT_MS and MAX_UNAUTHENTICATED_CLIENTS, unless set. */
    guint                hello_timeout_ms;
    guint                max_unauthenticated;

    /* Said once per crowd of refused connections, not once per refusal. */
    gboolean             warned_crowd;

    /*
     * The context the server was started on, which every connection's
     * I/O and timers use (VENTURE #767).  NULL until started.
     */
    GMainContext        *context;

    /*
     * What holds a reply back until the work it depends on has landed
     * (VENTURE #358): stamped when a request is dispatched, consulted
     * when its reply is sent.  NULL: every reply goes at once.
     */
    ClawtIpcReplyStamp   reply_stamp;
    ClawtIpcReplyGate    reply_gate;
    gpointer             reply_gate_data;
    guint64              current_stamp;

    /*
     * Whose request is being handled right now.
     *
     * Set only around the handler call, which is synchronous and on the
     * main context, so there is exactly one -- that is what lets
     * clawt_ipc_server_defer() know which connection to answer into
     * without threading a client pointer through a handler signature that
     * every other request has no use for.
     */
    Client *current;

    /* ... and whether it is a fed.* frame, whose reply no gate holds. */
    gboolean current_is_fed;

    /* The next connection's id; 0 is never one, so it can mean none. */
    guint64 next_client_id;
};

enum {
    SIGNAL_CLIENT_CLOSED,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(ClawtIpcServer, clawt_ipc_server, G_TYPE_OBJECT)

static void
listener_free(gpointer data)
{
    Listener *listener = data;

    g_free(listener->host);
    g_free(listener);
}

static void read_next(Client *client);
static void flush_pending(Client *client);
static void client_unref(gpointer data);
static void client_close(Client *client);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(Client, client_unref)

ClawtIpcServer *
clawt_ipc_server_new(const gchar *socket_path)
{
    ClawtIpcServer *self;

    g_return_val_if_fail(socket_path != NULL, NULL);

    self = g_object_new(CLAWT_TYPE_IPC_SERVER, NULL);
    self->socket_path = clawt_expand_path(socket_path);
    self->listeners = g_ptr_array_new_with_free_func(listener_free);

    return self;
}

void
clawt_ipc_server_set_handler(ClawtIpcServer  *self,
                             ClawtIpcHandler  handler,
                             gpointer         user_data,
                             GDestroyNotify   destroy)
{
    g_return_if_fail(CLAWT_IS_IPC_SERVER(self));

    if (self->handler_destroy != NULL && self->handler_data != NULL)
        self->handler_destroy(self->handler_data);

    self->handler = handler;
    self->handler_data = user_data;
    self->handler_destroy = destroy;
}

void
clawt_ipc_server_set_token(ClawtIpcServer *self, const gchar *token)
{
    g_return_if_fail(CLAWT_IS_IPC_SERVER(self));

    if (g_strcmp0(self->tcp_token, token) == 0)
        return;

    g_free(self->tcp_token);
    self->tcp_token = g_strdup(token);
    self->token_serial++;
}

void
clawt_ipc_server_set_device_store(ClawtIpcServer *self,
                                  ClawtDeviceStore *store)
{
    g_return_if_fail(CLAWT_IS_IPC_SERVER(self));
    g_return_if_fail(store == NULL || CLAWT_IS_DEVICE_STORE(store));

    if (store != NULL)
        g_object_ref(store);

    g_clear_object(&self->devices);
    self->devices = store;
}

gboolean
clawt_ipc_server_check_credential(ClawtIpcServer *self, const gchar *token,
                                  gint64 now, gchar **device_id)
{
    g_autofree gchar *found = NULL;

    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), FALSE);

    if (device_id != NULL)
        *device_id = NULL;

    /*
     * Compared in constant time, like every webhook secret in this tree.
     * g_strcmp0() stops at the first byte that differs, and this is the
     * credential guarding the network listener -- the one that can start
     * agents and run commands.  The link server's own comparison skips
     * this and says why in as many words; that reason is about both ends
     * being local and does not reach here.
     *
     * The owner token first, and decided by itself: nothing a device
     * store holds -- or loses -- can change whether it opens the door.
     */
    if (self->tcp_token != NULL && clawt_secure_equals(token,
                                                       self->tcp_token))
        return TRUE;

    if (self->devices == NULL)
        return FALSE;

    found = clawt_device_store_authenticate(self->devices, token, now);

    if (found == NULL)
        return FALSE;

    if (device_id != NULL)
        *device_id = g_steal_pointer(&found);

    return TRUE;
}

const gchar *
clawt_ipc_server_get_current_device(ClawtIpcServer *self)
{
    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), NULL);

    return (self->current != NULL) ? self->current->device_id : NULL;
}

gboolean
clawt_ipc_server_filtering_read_only(ClawtIpcServer *self)
{
    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), FALSE);

    return self->filtering_read_only;
}

const gchar *
clawt_ipc_server_get_current_agent(ClawtIpcServer *self)
{
    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), NULL);

    return (self->current != NULL) ? self->current->agent_id : NULL;
}

gboolean
clawt_ipc_server_device_is_connected(ClawtIpcServer *self, const gchar *id)
{
    guint i;

    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), FALSE);

    for (i = 0; id != NULL && i < self->clients->len; i++) {
        Client *client = g_ptr_array_index(self->clients, i);

        if (!client->closing && g_strcmp0(client->device_id, id) == 0)
            return TRUE;
    }

    return FALSE;
}

guint
clawt_ipc_server_close_device(ClawtIpcServer *self, const gchar *id)
{
    guint closed = 0;
    guint i;

    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), 0);

    if (id == NULL)
        return 0;

    /* Backwards: client_close() removes from the array it is walking. */
    for (i = self->clients->len; i > 0; i--) {
        Client *client = g_ptr_array_index(self->clients, i - 1);

        if (g_strcmp0(client->device_id, id) != 0)
            continue;

        client_close(client);
        closed++;
    }

    return closed;
}

GPtrArray *
clawt_ipc_server_sweep_devices(ClawtIpcServer *self, gint64 now)
{
    GPtrArray *expired;
    guint i;

    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), NULL);

    if (self->devices == NULL)
        return g_ptr_array_new_with_free_func(g_free);

    for (i = 0; i < self->clients->len; i++) {
        Client *client = g_ptr_array_index(self->clients, i);

        if (client->device_id != NULL && !client->closing)
            clawt_device_store_touch(self->devices, client->device_id, now);
    }

    expired = clawt_device_store_expire_idle(self->devices, now);

    for (i = 0; i < expired->len; i++)
        clawt_ipc_server_close_device(self,
                                      g_ptr_array_index(expired, i));

    return expired;
}

void
clawt_ipc_server_add_listener(ClawtIpcServer *self, const gchar *host,
                              guint16 port, gboolean optional)
{
    Listener *listener;
    guint i;

    g_return_if_fail(CLAWT_IS_IPC_SERVER(self));
    g_return_if_fail(host != NULL && *host != '\0');
    g_return_if_fail(port != 0);

    /*
     * Binding the same address and port twice fails with EADDRINUSE
     * against ourselves, which reads as another daemon already running --
     * the one diagnosis that sends a person hunting for a process that is
     * not there.
     */
    for (i = 0; i < self->listeners->len; i++) {
        Listener *existing = g_ptr_array_index(self->listeners, i);

        if (existing->port == port &&
            g_strcmp0(existing->host, host) == 0) {
            /*
             * Asked for by name as well as automatically: the name wins,
             * so a person who wrote it on the command line gets an error
             * rather than a warning if it will not bind.
             */
            if (!optional)
                existing->optional = FALSE;

            return;
        }
    }

    listener = g_new0(Listener, 1);
    listener->host = g_strdup(host);
    listener->port = port;
    listener->optional = optional;

    g_ptr_array_add(self->listeners, listener);
}

void
clawt_ipc_server_clear_listeners(ClawtIpcServer *self)
{
    g_return_if_fail(CLAWT_IS_IPC_SERVER(self));

    g_ptr_array_set_size(self->listeners, 0);
}

gboolean
clawt_ipc_server_is_listening_on(ClawtIpcServer *self, const gchar *host,
                                 guint16 port)
{
    guint i;

    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), FALSE);
    g_return_val_if_fail(host != NULL, FALSE);

    for (i = 0; i < self->listeners->len; i++) {
        Listener *listener = g_ptr_array_index(self->listeners, i);

        if (listener->bound && listener->port == port &&
            g_strcmp0(listener->host, host) == 0)
            return TRUE;
    }

    return FALSE;
}

gchar **
clawt_ipc_server_list_bound(ClawtIpcServer *self)
{
    g_autoptr(GPtrArray) out = g_ptr_array_new();
    guint i;

    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), NULL);

    for (i = 0; i < self->listeners->len; i++) {
        Listener *listener = g_ptr_array_index(self->listeners, i);

        if (!listener->bound)
            continue;

        g_ptr_array_add(out, strchr(listener->host, ':') != NULL
            ? g_strdup_printf("[%s]:%u", listener->host, listener->port)
            : g_strdup_printf("%s:%u", listener->host, listener->port));
    }

    g_ptr_array_add(out, NULL);

    return (gchar **)g_ptr_array_free(g_steal_pointer(&out), FALSE);
}

void
clawt_ipc_server_set_tls(ClawtIpcServer *self, const gchar *certificate_path,
                         const gchar *key_path)
{
    g_return_if_fail(CLAWT_IS_IPC_SERVER(self));

    g_free(self->tls_certificate);
    g_free(self->tls_key);

    self->tls_certificate = g_strdup(certificate_path);
    self->tls_key = g_strdup(key_path);
}

const gchar *
clawt_ipc_server_get_socket_path(ClawtIpcServer *self)
{
    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), NULL);

    return self->socket_path;
}

void
clawt_ipc_server_set_write_timeout(ClawtIpcServer *self, guint timeout_ms)
{
    g_return_if_fail(CLAWT_IS_IPC_SERVER(self));

    self->write_timeout_ms = (timeout_ms > 0) ? timeout_ms : WRITE_TIMEOUT_MS;
}

void
clawt_ipc_server_set_agent_connections(ClawtIpcServer *self,
                                       guint           max_connections)
{
    g_return_if_fail(CLAWT_IS_IPC_SERVER(self));

    self->max_agent_clients = (max_connections > 0) ? max_connections
                                                    : AGENT_SOCKET_CLIENTS;
}

void
clawt_ipc_server_set_admission(ClawtIpcServer *self,
                               guint           hello_timeout_ms,
                               guint           max_unauthenticated)
{
    g_return_if_fail(CLAWT_IS_IPC_SERVER(self));

    self->hello_timeout_ms = (hello_timeout_ms > 0) ? hello_timeout_ms
                                                    : HELLO_TIMEOUT_MS;
    self->max_unauthenticated = (max_unauthenticated > 0)
        ? max_unauthenticated : MAX_UNAUTHENTICATED_CLIENTS;
}

guint
clawt_ipc_server_count_clients(ClawtIpcServer *self)
{
    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), 0);

    return self->clients->len;
}

/* ── Client bookkeeping ──────────────────────────────────────────── */

static void
client_free(gpointer data)
{
    Client *client = data;

    if (client->pending != NULL)
        g_string_free(client->pending, TRUE);

    g_clear_pointer(&client->inbound, clawt_line_reader_free);
    g_clear_pointer(&client->context, g_main_context_unref);

    g_clear_pointer(&client->writing_bytes, g_bytes_unref);
    g_clear_object(&client->io_cancel);
    g_free(client->device_id);
    g_free(client->agent_id);
    g_free(client->peer_fleet);

    g_clear_object(&client->input);
    g_clear_object(&client->tls);
    g_clear_object(&client->connection);
    g_free(client);
}

static Client *
client_ref(Client *client)
{
    client->ref_count++;

    return client;
}

static void
client_unref(gpointer data)
{
    Client *client = data;

    if (--client->ref_count > 0)
        return;

    client_free(client);
}

/* Stops the write-progress timer, if one is armed. */
static void
client_disarm_write_timer(Client *client)
{
    if (client->write_timer == NULL)
        return;

    g_source_destroy(client->write_timer);
    g_clear_pointer(&client->write_timer, g_source_unref);
}

/* Stops the hello deadline, if one is armed. */
static void
client_disarm_hello_timer(Client *client)
{
    if (client->hello_timer == NULL)
        return;

    g_source_destroy(client->hello_timer);
    g_clear_pointer(&client->hello_timer, g_source_unref);
}

/*
 * Whether this connection has still to say who it is: not authenticated
 * as the owner or a device, and not a fleet that said fed.hello.
 */
static gboolean
client_is_unproven(const Client *client)
{
    return !client->authenticated && client->peer_fleet == NULL &&
           !client->closing;
}

/*
 * Drops a client, never waiting on it.
 *
 * The socket is closed first, always, and only then the streams over
 * it.  Closing a TLS stream sends a close-notify: a blocking write, on
 * the daemon's only loop, to a peer that may have stopped reading.  A
 * federated fleet that suspended mid-connection left the send buffer
 * full, so the close-notify waited for the kernel's retransmit timeout
 * -- about fifteen minutes -- and every tool call of every agent queued
 * behind it.  The client end was fixed the same way in #44; the line
 * protocol never relies on a close-notify.
 */
static void
client_close(Client *client)
{
    GSocket *socket = NULL;
    ClawtIpcServer *server;

    if (client->closing)
        return;

    client->closing = TRUE;

    client_disarm_write_timer(client);
    client_disarm_hello_timer(client);

    if (client->io_cancel != NULL)
        g_cancellable_cancel(client->io_cancel);

    if (client->connection != NULL)
        socket = g_socket_connection_get_socket(client->connection);
    if (socket != NULL)
        g_socket_close(socket, NULL);

    if (client->tls != NULL)
        g_io_stream_close(client->tls, NULL, NULL);
    if (client->connection != NULL)
        g_io_stream_close(G_IO_STREAM(client->connection), NULL, NULL);

    /*
     * The client can outlive the server: a deferred reply holds it, and
     * a check still running when the daemon went answers into it later.
     * Its server pointer is unowned, so it is cleared here, before the
     * array drops what may be the server's last say in the matter --
     * routine.test answering after the daemon was disposed read the
     * freed server's reply gate through it.
     */
    server = client->server;
    client->server = NULL;

    /*
     * Told before the array drops it, with the server still whole: a
     * listener (remote view's desk) fails the calls it routed to this
     * connection, and must not find it in the array when it looks.
     * Nothing about the client is passed but its number.
     */
    if (server != NULL) {
        /* Read before the array's unref, which may be the last. */
        guint64 id = client->id;

        g_ptr_array_remove(server->clients, client);
        g_signal_emit(server, signals[SIGNAL_CLIENT_CLOSED], 0, id);
    }
}

static gboolean
on_write_timeout(gpointer user_data)
{
    Client *client = user_data;

    g_clear_pointer(&client->write_timer, g_source_unref);

    g_warning("ipc: a write to a %s made no progress for %u ms; it has "
              "stopped reading, so its connection is dropped",
              client->peer_fleet != NULL || client->draining ? "federated fleet" : "client",
              client->server->write_timeout_ms);

    client_close(client);

    return G_SOURCE_REMOVE;
}

static void on_write_done(GObject *source, GAsyncResult *result,
                          gpointer user_data);

/*
 * Writes what is left of the buffer in flight, with the timer re-armed.
 *
 * A write at a time rather than g_output_stream_write_all_async(), so
 * that a slow but healthy client -- a large transcript over a thin
 * link -- keeps going for as long as bytes keep moving, and only one
 * that takes nothing at all is given up on.
 */
static void
write_rest(Client *client)
{
    const guchar *data;
    gsize length = 0;

    client_disarm_write_timer(client);

    client->write_timer = g_timeout_source_new(client->server->write_timeout_ms);
    g_source_set_callback(client->write_timer, on_write_timeout,
                          client_ref(client), client_unref);
    g_source_attach(client->write_timer, client->context);

    /*
     * The pointer and the length are taken before the call, not inside
     * its argument list: C does not define the order arguments are
     * evaluated, so passing g_bytes_get_data(..., &length) alongside
     * `length` can hand over a length read before it was set.
     */
    data = g_bytes_get_data(client->writing_bytes, &length);

    /* On the connection's own context, whoever is writing (#767). */
    g_main_context_push_thread_default(client->context);
    g_output_stream_write_async(client->output,
                                data + client->write_offset,
                                length - client->write_offset,
                                G_PRIORITY_DEFAULT, client->io_cancel,
                                on_write_done, client_ref(client));
    g_main_context_pop_thread_default(client->context);
}

static void
on_write_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(Client) client = user_data;
    g_autoptr(GError) error = NULL;
    gssize written;

    written = g_output_stream_write_finish(G_OUTPUT_STREAM(source), result,
                                           &error);

    /* Closed while the write was out: there is nothing left to do. */
    if (client->closing)
        return;

    if (written < 0) {
        client->writing = FALSE;
        g_clear_pointer(&client->writing_bytes, g_bytes_unref);

        /*
         * A write failure is the ordinary way a client goes away -- the
         * terminal was closed, the GUI quit.  Dropping it quietly is
         * right; the daemon carries on.
         */
        client_close(client);
        return;
    }

    client->write_offset += (gsize)written;

    if (client->write_offset < g_bytes_get_size(client->writing_bytes)) {
        write_rest(client);
        return;
    }

    client_disarm_write_timer(client);
    client->writing = FALSE;
    g_clear_pointer(&client->writing_bytes, g_bytes_unref);

    /* Anything queued while that write was in flight goes next. */
    if (client->pending->len > 0)
        flush_pending(client);
    else if (client->draining)
        /* The last of it is written: the close it was waiting for. */
        client_close(client);
}

static void
flush_pending(Client *client)
{
    if (client->writing || client->closing || client->pending->len == 0)
        return;

    /*
     * The bytes being written are detached from the queue first.
     *
     * An async write keeps the pointer and length it is given for as
     * long as the write takes, which for a peer that has stopped reading
     * is many main-loop turns.  Appending to the same GString in that
     * window can reallocate it, and GIO then reads freed memory --
     * sending whatever now occupies it to the peer, which may be another
     * client's data.  Handing over an immutable copy costs one memcpy
     * per flush and removes the whole class of problem.
     */
    g_clear_pointer(&client->writing_bytes, g_bytes_unref);
    client->writing_bytes = g_bytes_new(client->pending->str,
                                        client->pending->len);
    client->write_offset = 0;
    g_string_truncate(client->pending, 0);

    client->writing = TRUE;

    write_rest(client);
}

/*
 * Closes @client once everything already queued for it is written.
 *
 * clawt_ipc_server_close_fleet() used to close at once, and a close
 * cancels the write in flight and drops the queue behind it: a revoke
 * pushed to a fleet just before its connections were closed was lost
 * whenever an earlier write to that connection -- a roster, say -- had
 * not finished (VENTURE #363).  The connection stops being the fleet's
 * at once, so no push and no request reaches it, and goes when the last
 * write completes, fails, or makes no progress for the write timeout.
 */
static void
client_close_when_written(Client *client)
{
    if (client->closing || client->draining)
        return;

    g_clear_pointer(&client->peer_fleet, g_free);
    client->draining = TRUE;

    if (client->writing)
        return;
    if (client->pending->len > 0)
        flush_pending(client);
    else
        client_close(client);
}

/*
 * What is sent in place of a frame over the limit: an error to the same
 * request, or nothing when the frame answers none.
 */
static JsonNode *
refuse_oversized(JsonNode *frame, gsize length)
{
    const gchar *kind = clawt_ipc_frame_get_kind(frame);
    g_autofree gchar *message = NULL;

    if (clawt_ipc_frame_get_id(frame) == NULL) {
        g_warning("ipc: a %s frame of %" G_GSIZE_FORMAT " bytes was not "
                  "sent; the limit is %d", kind != NULL ? kind : "nameless",
                  length, CLAWT_IPC_MAX_FRAME_BYTES);
        return NULL;
    }

    message = g_strdup_printf(
        "the reply to %s is %" G_GSIZE_FORMAT " bytes, over the %d byte "
        "(8 MiB) limit on one frame; ask for less at once%s",
        kind != NULL ? kind : "this request", length,
        CLAWT_IPC_MAX_FRAME_BYTES,
        g_strcmp0(kind, "task.list") == 0
            ? ", with a smaller --limit or only the --fields you need"
            : ", with a smaller limit or a narrower question");

    return clawt_ipc_error_new(frame, CLAWT_ERROR_PROTOCOL, message);
}

/* Returns: whether @frame itself was queued for the client */
static gboolean
client_send_wiping(Client *client, JsonNode *frame, gboolean wipe)
{
    g_autofree gchar *line = NULL;
    gsize length;
    gboolean sent = FALSE;

    if (client->closing || client->draining || frame == NULL)
        return FALSE;

    line = clawt_ipc_frame_to_line(frame);

    /*
     * A file's or a program's bytes can reach a reply, and a client drops
     * a whole frame that is not UTF-8: it then waited for the answer it
     * had been sent.  Mended here, unlike what a client sends, because
     * there is nobody to hand it back to.
     */
    if (!g_utf8_validate(line, -1, NULL)) {
        gchar *valid = g_utf8_make_valid(line, -1);

        if (wipe)
            explicit_bzero(line, strlen(line));
        g_free(line);
        line = valid;
    }
    length = strlen(line);

    /*
     * Never a frame the other end will refuse (VENTURE #926).  It was
     * sent, read in full and dropped by a client that then waited out
     * its timeout; now the request is answered, with what to do.  The
     * newline is not part of the frame.
     */
    if (length - 1 > CLAWT_IPC_MAX_FRAME_BYTES) {
        g_autoptr(JsonNode) refusal = refuse_oversized(frame, length - 1);

        if (refusal != NULL)
            client_send_wiping(client, refusal, FALSE);
    } else if (client->pending->len +
               (client->writing_bytes != NULL
                    ? g_bytes_get_size(client->writing_bytes) : 0) +
               length > MAX_PENDING_BYTES) {
        g_info("ipc: a client stopped reading; closing its connection");
        client_close(client);
    } else {
        g_string_append(client->pending, line);
        flush_pending(client);
        sent = TRUE;
    }

    /*
     * A reply carrying a secret: this serialised copy is overwritten
     * before it is freed.  The connection's own write buffer is not
     * (docs/ipc-protocol.org, "What the daemon cannot wipe").
     */
    if (wipe)
        explicit_bzero(line, length);

    return sent;
}

static gboolean
client_send(Client *client, JsonNode *frame)
{
    return client_send_wiping(client, frame, FALSE);
}

/* ── Deferred replies ────────────────────────────────────────────── */

struct _ClawtIpcPending {
    Client   *client;    /* owned */
    JsonNode *request;   /* owned */
    guint64   stamp;     /* the reply gate's stamp at dispatch */
    gboolean  gated;     /* the gate has seen it: send as it stands */
    gchar    *secret;    /* a reply member scrubbed once sent, or NULL */
};

/* How many secret reply members have been scrubbed, for tests. */
static gint secret_scrubs = 0;

void
clawt_ipc_pending_set_secret_member(ClawtIpcPending *self,
                                    const gchar     *member)
{
    g_return_if_fail(self != NULL);

    g_free(self->secret);
    self->secret = g_strdup(member);
}

guint
clawt_ipc_server_count_secret_scrubs(void)
{
    return (guint)g_atomic_int_get(&secret_scrubs);
}

/* Overwrites @member of @response's payload in place, if it is a string. */
static void
scrub_secret(JsonNode *response, const gchar *member)
{
    JsonObject *payload = clawt_ipc_frame_get_payload(response);
    JsonNode *node;
    const gchar *text;

    if (payload == NULL || !json_object_has_member(payload, member))
        return;

    node = json_object_get_member(payload, member);
    if (!JSON_NODE_HOLDS_VALUE(node) ||
        json_node_get_value_type(node) != G_TYPE_STRING)
        return;

    text = json_node_get_string(node);
    if (text != NULL) {
        explicit_bzero((gchar *)text, strlen(text));
        g_atomic_int_inc(&secret_scrubs);
    }
}

gboolean
clawt_ipc_server_can_defer(ClawtIpcServer *self)
{
    return self != NULL && CLAWT_IS_IPC_SERVER(self) && self->current != NULL;
}

ClawtIpcPending *
clawt_ipc_server_defer(ClawtIpcServer *self, JsonNode *request)
{
    ClawtIpcPending *pending;

    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), NULL);
    g_return_val_if_fail(request != NULL, NULL);

    if (self->current == NULL) {
        g_warning("ipc: a reply was deferred outside a request");
        return NULL;
    }

    pending = g_new0(ClawtIpcPending, 1);
    pending->client = client_ref(self->current);
    pending->client->owed++;
    pending->request = json_node_ref(request);
    pending->stamp = self->current_stamp;

    /* Another fleet's answer depends on no file of an agent's. */
    pending->gated = self->current_is_fed;

    return pending;
}

gboolean
clawt_ipc_pending_is_connected(ClawtIpcPending *self)
{
    g_return_val_if_fail(self != NULL, FALSE);

    return !self->client->closing && !self->client->draining;
}

void
clawt_ipc_pending_set_fleet(ClawtIpcPending *self, const gchar *fleet)
{
    Client *client;

    g_return_if_fail(self != NULL);
    g_return_if_fail(fleet != NULL);

    client = self->client;
    if (client->closing || client->draining)
        return;

    g_free(client->peer_fleet);
    client->peer_fleet = g_strdup(fleet);
    /* A fleet, not a client: no event stream, ever. */
    client->subscribed = FALSE;
    client_disarm_hello_timer(client);
}

void
clawt_ipc_server_set_reply_gate(ClawtIpcServer     *self,
                                ClawtIpcReplyStamp  stamp,
                                ClawtIpcReplyGate   gate,
                                gpointer            user_data)
{
    g_return_if_fail(CLAWT_IS_IPC_SERVER(self));

    self->reply_stamp = stamp;
    self->reply_gate = gate;
    self->reply_gate_data = user_data;
}

/*
 * Whose request is being served, for as long as a handler runs.
 *
 * A handler can iterate the loop, and another connection's request is
 * then served from inside it.  Clearing these afterwards, rather than
 * putting the outer ones back, left the outer handler with no connection:
 * a deferral it made next was refused, so its request was answered inline
 * or never, and an agent's connection stopped being one (VENTURE #1023).
 */
typedef struct {
    Client  *client;
    guint64  stamp;
    gboolean is_fed;
} Serving;

static Serving
serving_enter(ClawtIpcServer *self, Client *client, guint64 stamp,
              gboolean is_fed)
{
    Serving outer;

    outer.client = self->current;
    outer.stamp = self->current_stamp;
    outer.is_fed = self->current_is_fed;

    self->current = client;
    self->current_stamp = stamp;
    self->current_is_fed = is_fed;

    return outer;
}

static void
serving_leave(ClawtIpcServer *self, const Serving *outer)
{
    self->current = outer->client;
    self->current_stamp = outer->stamp;
    self->current_is_fed = outer->is_fed;
}

/*
 * Whether whoever sent @client's request may still have it served.  A
 * revoke closes the device's connections, and a request it had waiting
 * ran all the same: what it was allowed was judged when it arrived.
 */
static gboolean
client_still_stands(ClawtIpcServer *self, Client *client)
{
    if (client->closing || client->draining)
        return FALSE;

    if (client->owner_token != 0 && client->owner_token != self->token_serial)
        return FALSE;

    if (client->device_id != NULL) {
        g_autoptr(ClawtDevice) device = self->devices != NULL
            ? clawt_device_store_lookup(self->devices, client->device_id)
            : NULL;

        return device != NULL;
    }

    return TRUE;
}

JsonNode *
clawt_ipc_server_dispatch_pending(ClawtIpcServer          *self,
                                  ClawtIpcPending         *pending,
                                  ClawtIpcPendingDispatch  func,
                                  gpointer                 user_data)
{
    Serving outer;
    JsonNode *reply;

    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), NULL);
    g_return_val_if_fail(pending != NULL && func != NULL, NULL);

    if (!client_still_stands(self, pending->client)) {
        g_message("ipc: %s was not run: whoever sent it has gone",
                  clawt_ipc_frame_get_kind(pending->request));
        return NULL;
    }

    /*
     * The request's own connection is current again, so whatever the
     * handler asks of it -- who the agent on it is, whether it may defer
     * once more -- is answered as at the first dispatch.
     */
    outer = serving_enter(self, pending->client, pending->stamp, FALSE);
    reply = func(pending->request, user_data);
    serving_leave(self, &outer);

    return reply;
}

JsonNode *
clawt_ipc_pending_get_request(ClawtIpcPending *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return self->request;
}

void
clawt_ipc_pending_respond(ClawtIpcPending *self, JsonNode *response)
{
    ClawtIpcServer *server;

    g_return_if_fail(self != NULL);

    /*
     * Past the reply gate once: it may take the reply and hand it back
     * here later, and then it goes as it stands.
     */
    server = self->client->server;
    if (!self->gated && response != NULL && server != NULL &&
        server->reply_gate != NULL) {
        self->gated = TRUE;

        if (server->reply_gate(self, self->stamp, response,
                               server->reply_gate_data))
            return;
    }

    if (response != NULL) {
        client_send_wiping(self->client, response, self->secret != NULL);

        /* Sent (or dropped with its connection): the copy can go now. */
        if (self->secret != NULL)
            scrub_secret(response, self->secret);

        json_node_unref(response);
    }

    if (g_strcmp0(clawt_ipc_frame_get_kind(self->request), "fed.hello") == 0)
        self->client->proving_fleet = FALSE;

    self->client->owed--;
    client_unref(self->client);
    json_node_unref(self->request);
    g_free(self->secret);
    g_free(self);
}

/* ── Requests ────────────────────────────────────────────────────── */

static JsonNode *
handle_builtin(ClawtIpcServer *self, Client *client, JsonNode *request,
               gboolean *handled)
{
    const gchar *kind = clawt_ipc_frame_get_kind(request);
    JsonObject *payload = clawt_ipc_frame_get_payload(request);

    *handled = TRUE;

    if (g_strcmp0(kind, "control.hello") == 0) {
        g_autoptr(JsonBuilder) builder = json_builder_new();

        if (self->tcp_token != NULL && !client->authenticated) {
            const gchar *token = clawt_ipc_payload_string(payload, "token");
            g_autofree gchar *device_id = NULL;

            if (!clawt_ipc_server_check_credential(
                    self, token, g_get_real_time() / G_USEC_PER_SEC,
                    &device_id))
                return clawt_ipc_error_new(request, CLAWT_ERROR_AUTH,
                                           "that token was not accepted");

            client->authenticated = TRUE;
            client->device_id = g_steal_pointer(&device_id);
            if (client->device_id == NULL)
                client->owner_token = self->token_serial;
        }

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "version");
        json_builder_add_int_value(builder, CLAWT_IPC_VERSION);
        json_builder_set_member_name(builder, "daemon");
        json_builder_add_string_value(builder, CLAWT_VERSION_STRING);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    /*
     * A pairing code traded for a token of the device's own.
     *
     * Here rather than in the daemon's handler because it is answered
     * before authentication -- a device being paired has nothing to
     * authenticate with yet -- and because a success authenticates this
     * very connection, which only the server can see.  The reply is the
     * one place a token ever crosses IPC, and it goes to the device it
     * belongs to.
     */
    if (g_strcmp0(kind, "device.redeem") == 0) {
        g_autoptr(JsonBuilder) builder = json_builder_new();
        g_autoptr(GError) error = NULL;
        g_autofree gchar *token = NULL;
        g_autofree gchar *device_id = NULL;
        g_autoptr(ClawtDevice) device = NULL;

        if (self->devices == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                       "this daemon does not pair devices");

        token = clawt_device_store_redeem(
            self->devices, clawt_ipc_payload_string(payload, "code"),
            clawt_ipc_payload_string(payload, "name"),
            g_get_real_time() / G_USEC_PER_SEC, &device_id, &error);

        if (token == NULL)
            return clawt_ipc_error_new(request, error->code, error->message);

        device = clawt_device_store_lookup(self->devices, device_id);

        /*
         * From here on this connection *is* that device, whichever
         * socket it came in on -- including a unix one, which gives up
         * being the owner by asking to be paired.  One rule rather than
         * two, and it means revoking the device a moment later closes the
         * very connection that paired it, which is what anybody revoking
         * a device they just paired by mistake would expect.
         */
        client->authenticated = TRUE;
        client->owner_token = 0;
        g_free(client->device_id);
        client->device_id = g_strdup(device_id);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "version");
        json_builder_add_int_value(builder, CLAWT_IPC_VERSION);
        json_builder_set_member_name(builder, "daemon");
        json_builder_add_string_value(builder, CLAWT_VERSION_STRING);
        json_builder_set_member_name(builder, "id");
        json_builder_add_string_value(builder, device_id);
        json_builder_set_member_name(builder, "name");
        json_builder_add_string_value(
            builder, device != NULL ? clawt_device_get_name(device) : "");
        json_builder_set_member_name(builder, "token");
        json_builder_add_string_value(builder, token);
        json_builder_end_object(builder);

        /*
         * Told to everybody watching, so a Devices list open somewhere
         * grows the row and the countdown that was showing the code can
         * say it worked.  The event carries the id and the name only.
         */
        if (self->bus != NULL) {
            g_autoptr(ClawtEvent) event = clawt_event_new("device.paired",
                                                          NULL);

            clawt_event_set_detail(event, "device", device_id);
            clawt_event_set_detail(event, "name",
                                   device != NULL
                                       ? clawt_device_get_name(device) : "");
            clawt_event_bus_publish(self->bus, event);
        }

        memset(token, 0, strlen(token));

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "control.subscribe") == 0) {
        g_autoptr(JsonBuilder) builder = json_builder_new();
        g_autoptr(GPtrArray) missed = NULL;
        gboolean complete = TRUE;
        guint64 cursor;
        guint i;

        const gchar *epoch;

        client->subscribed = TRUE;
        cursor = (guint64)clawt_ipc_payload_int(payload, "cursor", 0);
        epoch = clawt_ipc_payload_string(payload, "epoch");

        /*
         * A cursor from another daemon (VENTURE #749): the client names
         * the epoch it last saw, and when that is not this bus's the
         * cursor is meaningless here.  Nothing is replayed -- the client
         * re-reads -- and it is told it did not resume.
         */
        if (self->bus != NULL && cursor != 0 && epoch != NULL &&
            *epoch != '\0' &&
            g_strcmp0(epoch, clawt_event_bus_get_epoch(self->bus)) != 0) {
            complete = FALSE;
        } else if (self->bus != NULL) {
            missed = clawt_event_bus_replay(self->bus, cursor, &complete);
        }

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "cursor");
        json_builder_add_int_value(
            builder, self->bus != NULL
                     ? (gint64)clawt_event_bus_get_cursor(self->bus) : 0);

        if (self->bus != NULL) {
            json_builder_set_member_name(builder, "epoch");
            json_builder_add_string_value(
                builder, clawt_event_bus_get_epoch(self->bus));
        }

        /*
         * Told plainly when the replay could not be completed.  A client
         * that quietly receives a partial replay carries the hole for the
         * rest of its life and shows stale state it has no way to notice.
         */
        json_builder_set_member_name(builder, "resumed");
        json_builder_add_boolean_value(builder, complete);
        json_builder_end_object(builder);

        {
            JsonNode *reply = clawt_ipc_response_new(
                request, json_builder_get_root(builder));

            client_send(client, reply);
            json_node_unref(reply);
        }

        for (i = 0; missed != NULL && i < missed->len; i++) {
            JsonNode *frame = clawt_ipc_event_new(
                g_ptr_array_index(missed, i));

            client_send(client, frame);
            json_node_unref(frame);
        }

        /* Already answered above. */
        return NULL;
    }

    *handled = FALSE;
    return NULL;
}

/*
 * `call.media`: this connection becomes a call's sound and pictures.
 *
 * It has to be fresh.  Something still to be written would land in the
 * middle of the media, and so would the answer to an earlier request.
 *
 * Returns: %FALSE when the connection is no longer the server's
 */
static gboolean
take_media(ClawtIpcServer *self, Client *client, JsonNode *request)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) empty = json_object_new();
    g_autoptr(JsonNode) accepted = clawt_ipc_response_new(
        request, json_node_init_object(json_node_alloc(), empty));
    g_autofree gchar *answer = clawt_ipc_frame_to_line(accepted);
    JsonNode *refusal;

    if (self->media_handler == NULL)
        g_set_error_literal(&error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                            "this daemon takes no calls");
    else if (client->writing || client->pending->len > 0 ||
             client->owed > 0 || client->subscribed ||
             clawt_line_reader_held(client->inbound) > 0)
        g_set_error_literal(&error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "call.media is the first and only frame of a "
                            "connection of its own, and its answer comes "
                            "before any media");
    else if (self->media_handler(self, clawt_ipc_frame_get_payload(request),
                                 client->tls != NULL
                                     ? client->tls
                                     : G_IO_STREAM(client->connection),
                                 client->connection, answer,
                                 self->media_handler_data, &error)) {
        /*
         * Not client_close(): the connection lives on, in other hands.
         * No read is out, because this one is still being dispatched.
         */
        client->closing = TRUE;
        client_disarm_write_timer(client);
        client_disarm_hello_timer(client);
        client->server = NULL;
        g_ptr_array_remove(self->clients, client);
        return FALSE;
    }

    refusal = clawt_ipc_error_new(request, error->code, error->message);
    client_send(client, refusal);
    json_node_unref(refusal);
    /* One guess to a connection. */
    client_close_when_written(client);
    return FALSE;
}

/*
 * One complete frame.
 *
 * Returns: %FALSE when the client was closed and the caller must stop.
 */
static gboolean
dispatch_line(Client *client, const gchar *line, gsize length)
{
    ClawtIpcServer *self = client->server;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) request = NULL;
    JsonNode *reply = NULL;
    gboolean handled = FALSE;

    client->heard_at = g_get_monotonic_time();

    if (length == 0) {
        /* A blank line is a keepalive, not a malformed frame. */
        return TRUE;
    }

    /* Being closed: still read, so its socket drains, but never served. */
    if (client->draining)
        return TRUE;

    request = clawt_ipc_frame_from_line(line, &error);

    if (request == NULL || !clawt_ipc_frame_validate(request, &error)) {
        reply = clawt_ipc_error_new(request, CLAWT_ERROR_PROTOCOL,
                                    error->message);
        client_send(client, reply);
        json_node_unref(reply);

        /*
         * One bad frame does not end the connection.  A client that sent
         * something malformed usually recovers, and dropping it turns a
         * message-level mistake into a session-level one.
         */
        return TRUE;
    }

    /*
     * A connection on an agent's own socket is put through the agent
     * filter before anything else looks at the frame -- the federation
     * door, the built-ins (control.subscribe would hand it every event
     * in the fleet, device.redeem would make it a paired device) and the
     * daemon's handler alike.  The filter decides from the one table of
     * agent verbs, and may rewrite the payload so the agent it names is
     * the connection's.  No filter installed means nothing is served.
     */
    if (client->agent_id != NULL) {
        g_autoptr(GError) refusal = NULL;
        gboolean served = FALSE;

        if (self->agent_filter != NULL) {
            self->filtering_read_only = client->read_only;
            served = self->agent_filter(self, client->agent_id, request,
                                        &refusal, self->agent_filter_data);
            self->filtering_read_only = FALSE;
        }

        if (!served) {
            reply = clawt_ipc_error_new(
                request,
                refusal != NULL ? refusal->code
                                : CLAWT_ERROR_PERMISSION_DENIED,
                refusal != NULL ? refusal->message
                                : "this agent socket serves no requests");
            client_send(client, reply);
            json_node_unref(reply);
            return TRUE;
        }
    }

    /*
     * Federation frames go to their own handler, before the token gate:
     * they authenticate themselves (every one is a signed envelope), and
     * a fleet dialling in has no owner token and must never be given one.
     * Anything else from a connection that said `fed.hello` is refused
     * here, at the one door, rather than in each handler.
     */
    if (g_str_has_prefix(clawt_ipc_frame_get_kind(request) != NULL
                         ? clawt_ipc_frame_get_kind(request) : "", "fed.")) {
        g_autofree gchar *became = NULL;

        if (self->fed_handler == NULL) {
            reply = clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                        "this daemon does not federate "
                                        "(federation.enabled is off)");
        } else {
            Serving outer;

            if (g_strcmp0(clawt_ipc_frame_get_kind(request), "fed.hello") == 0)
                client->proving_fleet = TRUE;
            outer = serving_enter(self, client, 0, TRUE);
            reply = self->fed_handler(self, request, client->peer_fleet,
                                      &became, self->fed_handler_data);
            serving_leave(self, &outer);
            /* Judged there and then; a deferred answer ends it instead. */
            if (reply != NULL)
                client->proving_fleet = FALSE;
            if (became != NULL) {
                g_free(client->peer_fleet);
                client->peer_fleet = g_steal_pointer(&became);
                /* A fleet, not a client: no event stream, ever. */
                client->subscribed = FALSE;
            }
        }
        if (reply != NULL) {
            client_send(client, reply);
            json_node_unref(reply);
        }
        return !client->closing;
    }

    if (client->peer_fleet != NULL || client->proving_fleet) {
        reply = clawt_ipc_error_new(request, CLAWT_ERROR_AUTH,
                                    "a fleet connection may send fed.* frames only");
        client_send(client, reply);
        json_node_unref(reply);
        return TRUE;
    }

    /* It carries a token of its own; no agent or fleet gets this far. */
    if (client->agent_id == NULL &&
        g_strcmp0(clawt_ipc_frame_get_kind(request), "call.media") == 0)
        return take_media(self, client, request);

    /*
     * The token is checked before anything is dispatched, including the
     * built-ins.  It used to be checked only in the fall-through path,
     * and control.subscribe is answered inside handle_builtin() -- so an
     * unauthenticated TCP peer could subscribe to the whole event stream
     * without ever saying control.hello.
     */
    if (self->tcp_token != NULL && !client->authenticated &&
        g_strcmp0(clawt_ipc_frame_get_kind(request), "control.hello") != 0 &&
        g_strcmp0(clawt_ipc_frame_get_kind(request), "device.redeem") != 0) {
        reply = clawt_ipc_error_new(
            request, CLAWT_ERROR_AUTH,
            "say control.hello with a token before anything else");
        client_send(client, reply);
        json_node_unref(reply);
        return TRUE;
    }

    reply = handle_builtin(self, client, request, &handled);

    if (!handled) {
        if (self->handler != NULL) {
            guint64 stamp = (self->reply_stamp != NULL)
                ? self->reply_stamp(self->reply_gate_data) : 0;
            Serving outer = serving_enter(self, client, stamp, FALSE);

            reply = self->handler(request, self->handler_data);
            serving_leave(self, &outer);

            /*
             * Through the gate like a deferred reply: a reply that
             * depends on a render still being written waits for it
             * (VENTURE #358), rather than telling a client a file says
             * something it does not say yet.
             */
            if (reply != NULL && self->reply_gate != NULL &&
                !client->closing) {
                ClawtIpcPending *pending = g_new0(ClawtIpcPending, 1);

                pending->client = client_ref(client);
                client->owed++;
                pending->request = json_node_ref(request);
                pending->stamp = stamp;
                clawt_ipc_pending_respond(pending, reply);
                reply = NULL;
            }
        } else {
            reply = clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                        "this daemon has no handler wired "
                                        "up");
        }
    }

    if (reply != NULL) {
        client_send(client, reply);
        json_node_unref(reply);
    }

    return !client->closing;
}

/*
 * Every whole frame in what has arrived, and a refusal for one that
 * cannot become whole.
 *
 * The limit is applied to the bytes held while looking for a newline --
 * before the next read rather than after it -- which is the difference
 * between refusing an over-long frame and buffering it first.
 */
static gboolean
drain_inbound(Client *client)
{
    for (;;) {
        g_autofree gchar *line = NULL;
        gsize length = 0;
        ClawtLineReaderResult found;

        found = clawt_line_reader_next(client->inbound, &line, &length);

        if (found == CLAWT_LINE_READER_MORE)
            return TRUE;

        if (found == CLAWT_LINE_READER_TOO_LONG) {
            JsonNode *reply = clawt_ipc_error_new(
                NULL, CLAWT_ERROR_PROTOCOL, "that frame is too large");

            client_send(client, reply);
            json_node_unref(reply);
            client_close(client);
            return FALSE;
        }

        if (!dispatch_line(client, line, length))
            return FALSE;

        /* Proved itself with that frame: no deadline any more. */
        if (!client_is_unproven(client))
            client_disarm_hello_timer(client);
    }
}

static void
on_bytes_read(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(Client) client = user_data;
    g_autoptr(GError) error = NULL;
    gssize got;

    got = g_input_stream_read_finish(G_INPUT_STREAM(source), result, &error);

    if (got <= 0) {
        client_close(client);
        return;
    }

    if (client->closing)
        return;

    clawt_line_reader_append(client->inbound, client->chunk, (gsize)got);

    if (!drain_inbound(client))
        return;

    read_next(client);
}

static void
read_next(Client *client)
{
    if (client->closing)
        return;

    g_main_context_push_thread_default(client->context);
    g_input_stream_read_async(client->input, client->chunk,
                              sizeof client->chunk, G_PRIORITY_DEFAULT,
                              client->io_cancel, on_bytes_read,
                              client_ref(client));
    g_main_context_pop_thread_default(client->context);
}

/*
 * A network connection that has not said who it is in time.  Holds a
 * reference to the client, released when the source goes.
 */
static gboolean
on_hello_timeout(gpointer user_data)
{
    Client *client = user_data;

    g_clear_pointer(&client->hello_timer, g_source_unref);

    if (client_is_unproven(client)) {
        g_debug("ipc: a network connection said nothing that identified "
                "it within %u ms; dropped",
                client->server != NULL ? client->server->hello_timeout_ms
                                       : 0);
        client_close(client);
    }

    return G_SOURCE_REMOVE;
}

/*
 * How many connections are waiting to say who they are, and the one that
 * has waited longest (the lowest id), or %NULL.
 */
static guint
count_unproven(ClawtIpcServer *self, Client **oldest)
{
    guint count = 0;
    guint i;

    *oldest = NULL;

    for (i = 0; i < self->clients->len; i++) {
        Client *client = g_ptr_array_index(self->clients, i);

        if (!client_is_unproven(client))
            continue;

        count++;

        if (*oldest == NULL || client->id < (*oldest)->id)
            *oldest = client;
    }

    return count;
}

/*
 * Takes one accepted connection on.  @agent_id is the agent whose own
 * socket it arrived on, or %NULL for the operator socket and the network
 * listeners; @read_only says that socket is the one in its container.
 */
static void
accept_client(ClawtIpcServer *self, GSocketConnection *connection,
              const gchar *agent_id, gboolean read_only)
{
    Client *client;
    gboolean is_unix;

    client = g_new0(Client, 1);
    client->ref_count = 1;
    client->server = self;
    client->id = ++self->next_client_id;
    client->heard_at = g_get_monotonic_time();
    client->connection = g_object_ref(connection);
    client->pending = g_string_new(NULL);
    client->inbound = clawt_line_reader_new(CLAWT_IPC_MAX_FRAME_BYTES);
    client->context = (self->context != NULL)
        ? g_main_context_ref(self->context)
        : g_main_context_ref_thread_default();
    client->io_cancel = g_cancellable_new();
    client->agent_id = g_strdup(agent_id);
    client->read_only = read_only;

    /*
     * A TCP connection speaks TLS when the daemon has a certificate.  The
     * handshake happens on the first read and write; nothing else here
     * changes.  It used to store the two paths and use neither, while
     * this file's header said it wrapped the listener -- so a configured
     * certificate protected nothing and the token crossed in the clear.
     */
    {
        g_autoptr(GSocketAddress) local_address =
            g_socket_connection_get_local_address(connection, NULL);

        if (self->tls_loaded != NULL && !G_IS_UNIX_SOCKET_ADDRESS(local_address)) {
            g_autoptr(GError) tls_error = NULL;

            client->tls = g_tls_server_connection_new(G_IO_STREAM(connection),
                                                      self->tls_loaded, &tls_error);
            if (client->tls == NULL) {
                g_warning("ipc: TLS refused a connection: %s", tls_error->message);
                g_io_stream_close(G_IO_STREAM(connection), NULL, NULL);
                client_free(client);
                return;
            }
        }
    }
    {
        GIOStream *stream = client->tls != NULL ? client->tls : G_IO_STREAM(connection);

        client->input = g_object_ref(g_io_stream_get_input_stream(stream));
        client->output = g_io_stream_get_output_stream(stream);
    }

    /*
     * A unix client is already authenticated by the socket's permissions:
     * it could only connect at all by being the owner.  A TCP client has
     * proved nothing yet, so it must present the token first.
     */
    {
        /*
         * get_local_address is (transfer full), so the address has to be
         * released -- once per connection, which adds up on a daemon that
         * has been running for a while.
         */
        g_autoptr(GSocketAddress) local =
            g_socket_connection_get_local_address(connection, NULL);

        is_unix = G_IS_UNIX_SOCKET_ADDRESS(local);
    }

    client->authenticated = is_unix;

    /*
     * And armed with keepalive, for the same reason the client end is.
     *
     * A subscriber whose route disappears is held here for ever
     * otherwise: the daemon goes on writing events into a socket nobody
     * is on the other end of, and the client stays in the list holding a
     * subscription that reaches nothing.  The kernel's own default idle
     * is two hours, which is long enough that a laptop lid closed at
     * lunchtime is still a live client at three.
     */
    if (!is_unix) {
        GSocket *socket = g_socket_connection_get_socket(connection);
        g_autoptr(GError) local = NULL;

        if (socket != NULL && !clawt_ipc_socket_keepalive(socket, &local))
            g_warning("ipc: %s; a client that goes away may not be "
                      "noticed", local->message);
    }

    /*
     * A network connection that has proved nothing is one of a bounded
     * number, and has a deadline to prove something by (VENTURE #766).
     *
     * When the number is reached the connection that has waited longest
     * is dropped to make room, rather than the new one refused: refusing
     * would let anybody who can open sockets faster than they time out
     * keep the operator's own client from ever getting in, while a real
     * client says hello within one round trip and is out of the count
     * long before a flood could reach it.
     */
    if (!client->authenticated) {
        Client *oldest = NULL;
        guint unproven = count_unproven(self, &oldest);

        if (unproven >= self->max_unauthenticated && oldest != NULL) {
            if (!self->warned_crowd) {
                g_warning("ipc: %u network connections have not said who "
                          "they are; dropping the oldest to admit the next",
                          unproven);
                self->warned_crowd = TRUE;
            }

            client_close(oldest);
        } else if (unproven + 1 < self->max_unauthenticated / 2) {
            self->warned_crowd = FALSE;
        }

        client->hello_timer = g_timeout_source_new(self->hello_timeout_ms);
        g_source_set_callback(client->hello_timer, on_hello_timeout,
                              client_ref(client), client_unref);
        g_source_attach(client->hello_timer, client->context);
    }

    g_ptr_array_add(self->clients, client);
    read_next(client);
}

static gboolean
on_incoming(GSocketService *service, GSocketConnection *connection,
            GObject *source, gpointer user_data)
{
    ClawtIpcServer *self = user_data;
    g_autoptr(GSocketAddress) local =
        g_socket_connection_get_local_address(connection, NULL);

    (void)service;
    (void)source;

    /*
     * The last few descriptors are for the operator's own socket, which
     * is how anybody finds out what took the rest.
     */
    if (!G_IS_UNIX_SOCKET_ADDRESS(local) &&
        clawt_descriptors_scarce(g_socket_get_fd(
            g_socket_connection_get_socket(connection)))) {
        g_warning("ipc: nearly out of file descriptors; a network "
                  "connection was turned away");
        g_io_stream_close(G_IO_STREAM(connection), NULL, NULL);
        return TRUE;
    }

    accept_client(self, connection, NULL, FALSE);

    return TRUE;
}

/*
 * How many connections are on @agent_id's own socket, or on the one in
 * its container, and which of them has been quiet for longest.  The two
 * are counted apart, so what runs in the container cannot push out the
 * agent's own tools.  One that is owed an answer is quiet
 * because it is waiting for it -- a tool call may take an hour, or wait
 * for a person to allow it -- so it goes only when they all are.
 */
static guint
count_agent_clients(ClawtIpcServer *self, const gchar *agent_id,
                    gboolean read_only, Client **quietest)
{
    guint count = 0;
    guint i;

    *quietest = NULL;

    for (i = 0; i < self->clients->len; i++) {
        Client *client = g_ptr_array_index(self->clients, i);

        if (client->closing || client->draining ||
            client->read_only != read_only ||
            g_strcmp0(client->agent_id, agent_id) != 0)
            continue;

        count++;
        if (*quietest == NULL ||
            (client->owed > 0) < ((*quietest)->owed > 0) ||
            ((client->owed > 0) == ((*quietest)->owed > 0) &&
             client->heard_at < (*quietest)->heard_at))
            *quietest = client;
    }

    return count;
}

/*
 * A connection on one agent's own socket: the same client, labelled with
 * the agent the daemon made that socket for.
 */
static gboolean
on_agent_incoming(GSocketService *service, GSocketConnection *connection,
                  GObject *source, gpointer user_data)
{
    AgentSocket *agent_socket = user_data;
    ClawtIpcServer *self = agent_socket->server;
    Client *quietest = NULL;
    guint count;

    (void)service;
    (void)source;

    /*
     * A small number each.  An agent's processes hold a handful of these
     * at a time; one that opened them without end used every descriptor
     * the daemon had, and the operator could not connect either (VENTURE
     * #1023).  The one quiet for longest goes, not the new one: what is
     * left behind by a process that forgot it is what fills the table.
     */
    count = count_agent_clients(self, agent_socket->agent_id,
                                agent_socket->read_only, &quietest);

    if (count >= self->max_agent_clients && quietest != NULL) {
        if (!agent_socket->warned_crowd)
            g_warning("ipc: agent %s has %u connections open; closing the "
                      "one quiet for longest for each new one",
                      agent_socket->agent_id, count);
        agent_socket->warned_crowd = TRUE;
        client_close(quietest);
    } else if (count + 1 < self->max_agent_clients / 2) {
        agent_socket->warned_crowd = FALSE;
    }

    accept_client(agent_socket->server, connection, agent_socket->agent_id,
                  agent_socket->read_only);

    return TRUE;
}

/* ── Events ──────────────────────────────────────────────────────── */

static void
on_bus_event(ClawtEventBus *bus, ClawtEvent *event, gpointer user_data)
{
    ClawtIpcServer *self = user_data;
    g_autoptr(JsonNode) frame = NULL;
    guint i;

    (void)bus;

    frame = clawt_ipc_event_new(event);

    /* Backwards: client_send() can close, which removes from the array. */
    for (i = self->clients->len; i > 0; i--) {
        Client *client = g_ptr_array_index(self->clients, i - 1);

        /*
         * Never an agent socket's connection, whatever it managed to
         * set: the event stream is the whole fleet's, other agents'
         * conversations included.  The filter already refuses
         * control.subscribe there; this is the second lock on the door.
         */
        if (client->subscribed && client->agent_id == NULL)
            client_send(client, frame);
    }
}

void
clawt_ipc_server_attach_bus(ClawtIpcServer *self, ClawtEventBus *bus)
{
    g_return_if_fail(CLAWT_IS_IPC_SERVER(self));
    g_return_if_fail(CLAWT_IS_EVENT_BUS(bus));

    if (self->bus != NULL && self->bus_handler != 0)
        g_signal_handler_disconnect(self->bus, self->bus_handler);

    /*
     * A reference rather than a borrowed pointer.  The handler has to be
     * disconnected at dispose time, and disconnecting from a bus that was
     * finalized first is a use-after-free -- which is exactly what happens
     * when a caller's cleanup order differs from the daemon's.
     */
    g_clear_object(&self->bus);
    self->bus = g_object_ref(bus);
    self->bus_handler = g_signal_connect(bus, "event",
                                         G_CALLBACK(on_bus_event), self);
}

void
clawt_ipc_server_set_federation_handler(ClawtIpcServer            *self,
                                        ClawtIpcFederationHandler  handler,
                                        gpointer                   user_data)
{
    g_return_if_fail(CLAWT_IS_IPC_SERVER(self));

    self->fed_handler = handler;
    self->fed_handler_data = user_data;
}

void
clawt_ipc_server_set_media_handler(ClawtIpcServer       *self,
                                   ClawtIpcMediaHandler  handler,
                                   gpointer              user_data)
{
    g_return_if_fail(CLAWT_IS_IPC_SERVER(self));

    self->media_handler = handler;
    self->media_handler_data = user_data;
}

guint
clawt_ipc_server_push_to_fleet(ClawtIpcServer *self, const gchar *fleet,
                               JsonNode *frame)
{
    guint sent = 0;
    guint i;

    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), 0);

    /* Backwards: client_send() can close, which removes from the array. */
    for (i = self->clients->len; i > 0; i--) {
        Client *client = g_ptr_array_index(self->clients, i - 1);

        if (client->peer_fleet != NULL && g_strcmp0(client->peer_fleet, fleet) == 0) {
            if (client_send(client, frame))
                sent++;
        }
    }
    return sent;
}

guint
clawt_ipc_server_close_fleet(ClawtIpcServer *self, const gchar *fleet)
{
    guint closed = 0;
    guint i;

    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), 0);

    for (i = self->clients->len; i > 0; i--) {
        Client *client = g_ptr_array_index(self->clients, i - 1);

        if (client->peer_fleet != NULL && g_strcmp0(client->peer_fleet, fleet) == 0) {
            client_close_when_written(client);
            closed++;
        }
    }
    return closed;
}

static Client *
find_client(ClawtIpcServer *self, guint64 id)
{
    guint i;

    if (id == 0)
        return NULL;

    for (i = 0; i < self->clients->len; i++) {
        Client *client = g_ptr_array_index(self->clients, i);

        if (client->id == id && !client->closing)
            return client;
    }
    return NULL;
}

guint64
clawt_ipc_server_get_current_client(ClawtIpcServer *self)
{
    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), 0);

    return self->current != NULL ? self->current->id : 0;
}

gboolean
clawt_ipc_server_client_is_open(ClawtIpcServer *self, guint64 id)
{
    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), FALSE);

    return find_client(self, id) != NULL;
}

gboolean
clawt_ipc_server_push_to(ClawtIpcServer *self, guint64 id, JsonNode *frame)
{
    Client *client;

    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), FALSE);
    g_return_val_if_fail(frame != NULL, FALSE);

    client = find_client(self, id);
    if (client == NULL)
        return FALSE;

    /*
     * client_send() can close the connection (a full queue); that emits
     * client-closed, which is how the caller learns that push was lost,
     * and it has then already dealt with it -- so that is still TRUE
     * here.  FALSE is a frame over the limit: nothing went and nothing
     * else will say so.
     */
    if (client_send(client, frame))
        return TRUE;

    return find_client(self, id) == NULL;
}

const gchar *
clawt_ipc_server_get_current_fleet(ClawtIpcServer *self)
{
    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), NULL);

    return self->current != NULL ? self->current->peer_fleet : NULL;
}

/* ── Lifecycle ───────────────────────────────────────────────────── */

/*
 * Removes a socket left behind by a daemon that did not shut down cleanly,
 * but only after checking nothing is listening on it: unlinking a live
 * socket would leave the running daemon's clients talking to a path that
 * no longer exists while this one silently takes over new connections.
 */
static gboolean
clear_stale_socket(const gchar *path, GError **error)
{
    g_autoptr(GSocketClient) probe_client = NULL;
    g_autoptr(GSocketAddress) address = NULL;
    g_autoptr(GSocketConnection) probe = NULL;

    if (!g_file_test(path, G_FILE_TEST_EXISTS))
        return TRUE;

    address = g_unix_socket_address_new(path);
    probe_client = g_socket_client_new();
    probe = g_socket_client_connect(probe_client,
                                    G_SOCKET_CONNECTABLE(address), NULL,
                                    NULL);

    if (probe != NULL) {
        g_io_stream_close(G_IO_STREAM(probe), NULL, NULL);
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
                    "another clawtilla daemon is already listening on %s",
                    path);
        return FALSE;
    }

    if (g_unlink(path) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not remove the stale socket %s: %s",
                    path, g_strerror(errno));
        return FALSE;
    }

    return TRUE;
}

/*
 * The `<ip>:<port>` form `clawtillad --bind` takes.
 *
 * Not a strrchr(':') job.  An IPv6 address is full of colons, so the last
 * one in `fd7a:115c:a1e0::1` is part of the address rather than a
 * separator -- splitting there yields a host of `fd7a:115c:a1e0:` and a
 * port of `:1`, neither of which is anything. The bracket form settles
 * it, and a bare IPv6 address with no port is accepted because it parses
 * whole and so cannot be mistaken for anything else.
 */
gboolean
clawt_ipc_parse_listen_address(const gchar *text, guint16 default_port,
                               gchar **out_host, guint16 *out_port,
                               GError **error)
{
    g_autofree gchar *host = NULL;
    g_autoptr(GInetAddress) inet = NULL;
    gint64 port = default_port;
    const gchar *colon;

    g_return_val_if_fail(out_host != NULL, FALSE);
    g_return_val_if_fail(out_port != NULL, FALSE);

    if (text == NULL || *text == '\0') {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "an address is required, as IP or IP:PORT");
        return FALSE;
    }

    if (*text == '[') {
        const gchar *close = strchr(text, ']');

        if (close == NULL) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "'%s' opens with '[' and never closes it; an IPv6 "
                        "address with a port is written [ADDRESS]:PORT",
                        text);
            return FALSE;
        }

        host = g_strndup(text + 1, (gsize)(close - text - 1));

        if (close[1] == ':')
            colon = close + 1;
        else if (close[1] == '\0')
            colon = NULL;
        else {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "'%s' has trailing text after the ']'", text);
            return FALSE;
        }
    } else {
        colon = strchr(text, ':');

        /*
         * More than one colon and no brackets: this is a bare IPv6
         * address, so every colon belongs to it and none is a separator.
         */
        if (colon != NULL && strchr(colon + 1, ':') != NULL) {
            host = g_strdup(text);
            colon = NULL;
        } else if (colon != NULL) {
            host = g_strndup(text, (gsize)(colon - text));
        } else {
            host = g_strdup(text);
        }
    }

    if (colon != NULL) {
        const gchar *digits = colon + 1;
        gchar *end = NULL;

        if (*digits == '\0') {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "'%s' ends with ':' and names no port", text);
            return FALSE;
        }

        port = g_ascii_strtoll(digits, &end, 10);

        if (end == NULL || *end != '\0') {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "'%s' is not a port", digits);
            return FALSE;
        }

        /*
         * Port 0 asks the kernel for any free port, which for a daemon
         * clients dial by number is the same as not listening: nothing
         * would know where to find it.
         */
        if (port <= 0 || port > G_MAXUINT16) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "%" G_GINT64_FORMAT " is not a port; it must be "
                        "between 1 and 65535", port);
            return FALSE;
        }
    }

    if (*host == '\0') {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' names a port but no address", text);
        return FALSE;
    }

    /*
     * Numeric only.  Resolving a name is a network round trip on the path
     * that starts the daemon -- which is exactly what daemon start may
     * not wait on -- and a name can resolve to an address on a different
     * network than the one intended.
     */
    inet = g_inet_address_new_from_string(host);

    if (inet == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' is not a numeric address; clawtillad binds "
                    "addresses rather than resolving names", host);
        return FALSE;
    }

    *out_host = g_steal_pointer(&host);
    *out_port = (guint16)port;

    return TRUE;
}

gboolean
clawt_ipc_server_start(ClawtIpcServer *self, GError **error)
{
    g_autoptr(GSocketAddress) address = NULL;
    g_autofree gchar *dir = NULL;

    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), FALSE);

    if (self->service != NULL)
        return TRUE;

    if (!clawt_check_socket_path(self->socket_path, error))
        return FALSE;

    dir = g_path_get_dirname(self->socket_path);
    if (!clawt_ensure_dir(dir, 0700, error))
        return FALSE;

    if (!clear_stale_socket(self->socket_path, error))
        return FALSE;

    /*
     * Every connection's I/O runs here (VENTURE #767): the context the
     * service accepts on, captured where it is started rather than at
     * each call that happens to write.
     */
    if (self->context == NULL)
        self->context = g_main_context_ref_thread_default();

    self->service = clawt_accept_service_new();
    address = g_unix_socket_address_new(self->socket_path);

    if (!g_socket_listener_add_address(G_SOCKET_LISTENER(self->service),
                                       address, G_SOCKET_TYPE_STREAM,
                                       G_SOCKET_PROTOCOL_DEFAULT, NULL,
                                       NULL, error)) {
        g_clear_object(&self->service);
        g_prefix_error(error, "listening on %s: ", self->socket_path);
        return FALSE;
    }

    /*
     * 0600.  Everything a client may do -- read transcripts, run commands
     * on an agent's computer, edit the config -- goes through this socket,
     * so its permissions are the whole access control on the unix path.
     */
    if (g_chmod(self->socket_path, 0600) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not restrict %s to the owner: %s",
                    self->socket_path, g_strerror(errno));
        clawt_ipc_server_stop(self);
        return FALSE;
    }

    if (self->listeners->len > 0) {
        guint i;
        guint bound = 0;

        /*
         * Refused without a token rather than started insecurely.  A unix
         * socket is protected by file permissions; a TCP port is reachable
         * by anything that can route to it, and defaulting to open would
         * turn one careless config line into a remote shell.
         */
        if (self->tcp_token == NULL || *self->tcp_token == '\0') {
            g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                                "a TCP listener needs a token: without one "
                                "it would accept anyone who can reach the "
                                "port");
            clawt_ipc_server_stop(self);
            return FALSE;
        }

        for (i = 0; i < self->listeners->len; i++) {
            Listener *listener = g_ptr_array_index(self->listeners, i);
            g_autoptr(GSocketAddress) tcp = NULL;
            g_autoptr(GInetAddress) inet = NULL;
            g_autoptr(GError) local = NULL;

            inet = g_inet_address_new_from_string(listener->host);

            if (inet == NULL) {
                if (listener->optional) {
                    g_warning("ipc: '%s' is not an address this can bind "
                              "to; carrying on without it", listener->host);
                    continue;
                }

                g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                            "'%s' is not an address this can bind to",
                            listener->host);
                clawt_ipc_server_stop(self);
                return FALSE;
            }

            tcp = g_inet_socket_address_new(inet, listener->port);

            if (!g_socket_listener_add_address(
                    G_SOCKET_LISTENER(self->service), tcp,
                    G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT, NULL,
                    NULL, &local)) {
                /*
                 * The unix socket is the daemon's real interface, and it
                 * is already bound by the time this runs.  Refusing to
                 * start over an address nobody asked for by name would
                 * mean one stale process, or a tailnet that came up
                 * twice, taking the whole fleet down with it.
                 */
                if (listener->optional) {
                    g_warning("ipc: could not listen on %s:%u (%s); "
                              "clients on other machines will not reach "
                              "this daemon", listener->host, listener->port,
                              local->message);
                    continue;
                }

                clawt_ipc_server_stop(self);
                g_propagate_prefixed_error(error, g_steal_pointer(&local),
                                           "listening on %s:%u: ",
                                           listener->host, listener->port);
                return FALSE;
            }

            listener->bound = TRUE;
            bound++;
            g_info("ipc: listening on %s:%u", listener->host,
                   listener->port);
        }

        /*
         * Only worth saying when something is actually listening.  A
         * daemon that bound no network address at all was warning about
         * the security of a listener it did not have.
         */
        if (bound > 0 && self->tls_certificate == NULL)
            g_warning("ipc: the TCP listener has no TLS certificate, so "
                      "the token crosses the network in the clear");
        if (bound > 0 && self->tls_certificate != NULL) {
            g_autoptr(GError) tls_error = NULL;

            g_clear_object(&self->tls_loaded);
            self->tls_loaded = g_tls_certificate_new_from_files(
                self->tls_certificate, self->tls_key, &tls_error);
            /* Named and refused: a listener that says TLS must be TLS. */
            if (self->tls_loaded == NULL) {
                g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "the TLS certificate %s and key %s could not be "
                            "read: %s", self->tls_certificate,
                            self->tls_key != NULL ? self->tls_key : "(none)",
                            tls_error->message);
                return FALSE;
            }
            g_info("ipc: the TCP listener speaks TLS (%s)", self->tls_certificate);
        }
    }

    g_signal_connect(self->service, "incoming", G_CALLBACK(on_incoming),
                     self);
    clawt_accept_start(self->service, FALSE);

    g_info("ipc: listening on %s", self->socket_path);

    return TRUE;
}

/* ── Agent sockets ───────────────────────────────────────────────── */

/*
 * Closes one agent's listener and takes its file away.  The connections
 * that came in on it are closed by clawt_ipc_server_remove_agent_socket()
 * first; by the time this runs from the table's destroy function the
 * server may be finalizing, and its client list is not this function's
 * to walk.
 */
static void
agent_socket_free(gpointer data)
{
    AgentSocket *agent_socket = data;

    if (agent_socket->service != NULL) {
        clawt_accept_stop(agent_socket->service);
        g_socket_listener_close(G_SOCKET_LISTENER(agent_socket->service));
        g_clear_object(&agent_socket->service);
    }

    if (agent_socket->path != NULL)
        g_unlink(agent_socket->path);

    g_free(agent_socket->agent_id);
    g_free(agent_socket->path);
    g_free(agent_socket);
}

void
clawt_ipc_server_set_agent_filter(ClawtIpcServer      *self,
                                  ClawtIpcAgentFilter  filter,
                                  gpointer             user_data,
                                  GDestroyNotify       destroy)
{
    g_return_if_fail(CLAWT_IS_IPC_SERVER(self));

    if (self->agent_filter_destroy != NULL && self->agent_filter_data != NULL)
        self->agent_filter_destroy(self->agent_filter_data);

    self->agent_filter = filter;
    self->agent_filter_data = user_data;
    self->agent_filter_destroy = destroy;
}

/*
 * Makes the sockets this thread creates next ones that a container may
 * connect to, or (@label false) ordinary ones again.
 *
 * SELinux judges a connect() by the label of the *listening* socket, which
 * is the daemon's own, and a container may not connect to that one however
 * its file is labelled: the bind mount is there, the mode is right, and the
 * answer is "permission denied".  A socket labelled container_t is what one
 * container may say to another, so the container's own confinement is left
 * exactly as it is.  Per thread, and undone before anything else is made.
 *
 * Nothing to do without SELinux.  A policy that does not allow the label is
 * said, since the only other sign is a refusal inside the container.
 */
static void
label_next_socket(gboolean label, const gchar *path)
{
    static const gchar attribute[] = "/proc/thread-self/attr/sockcreate";
    g_autofree gchar *own = NULL;
    g_autofree gchar *wanted = NULL;
    gint fd;

    if (label) {
        g_auto(GStrv) parts = NULL;

        if (!g_file_test("/sys/fs/selinux/enforce", G_FILE_TEST_EXISTS) ||
            !g_file_get_contents("/proc/thread-self/attr/current", &own,
                                 NULL, NULL))
            return;

        /* user:role:type:level; the level may hold colons of its own */
        parts = g_strsplit(own, ":", 4);
        if (g_strv_length(parts) < 4)
            return;

        wanted = g_strdup_printf("%s:%s:container_t:s0", parts[0], parts[1]);
    }

    fd = open(attribute, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return;

    /* An empty write is how the kernel takes "the default again". */
    if (write(fd, wanted != NULL ? wanted : "",
              wanted != NULL ? strlen(wanted) : 0) < 0 && label)
        g_warning("ipc: SELinux does not let the daemon label %s for a "
                  "container (%s): programs in the container cannot connect "
                  "to it", path, g_strerror(errno));

    close(fd);
}

static GSocket *socket_bind(const gchar *path, gboolean for_container,
                            GError **error);

GSocket *
clawt_ipc_agent_socket_bind(const gchar *path, GError **error)
{
    return socket_bind(path, FALSE, error);
}

GSocket *
clawt_ipc_read_socket_bind(const gchar *path, GError **error)
{
    return socket_bind(path, TRUE, error);
}

static GSocket *
socket_bind(const gchar *path, gboolean for_container, GError **error)
{
    g_autoptr(GSocketAddress) address = NULL;
    g_autoptr(GSocket) socket = NULL;
    g_autofree gchar *expanded = NULL;
    g_autofree gchar *dir = NULL;

    g_return_val_if_fail(path != NULL, NULL);

    expanded = clawt_expand_path(path);

    if (!clawt_check_socket_path(expanded, error))
        return NULL;

    /*
     * 0700 on the directory, as on the operator socket's: the socket's
     * own 0600 is set only after the bind, and the directory is what
     * covers the moment between.
     */
    dir = g_path_get_dirname(expanded);

    if (!clawt_ensure_dir(dir, 0700, error))
        return NULL;

    /*
     * A connect probe, which is the reason this is not on the main
     * context: a stale path is answered at once, and a live one whose
     * owner is not accepting can keep connect() waiting.
     */
    if (!clear_stale_socket(expanded, error))
        return NULL;

    if (for_container)
        label_next_socket(TRUE, expanded);
    socket = g_socket_new(G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_STREAM,
                          G_SOCKET_PROTOCOL_DEFAULT, error);
    if (for_container)
        label_next_socket(FALSE, expanded);

    if (socket == NULL) {
        g_prefix_error(error, "listening on %s: ", expanded);
        return NULL;
    }

    address = g_unix_socket_address_new(expanded);

    if (!g_socket_bind(socket, address, TRUE, error)) {
        g_prefix_error(error, "listening on %s: ", expanded);
        return NULL;
    }

    /* Bound, so the path is ours to unlink from here on a failure. */
    if (!g_socket_listen(socket, error)) {
        g_prefix_error(error, "listening on %s: ", expanded);
        g_socket_close(socket, NULL);
        g_unlink(expanded);
        return NULL;
    }

    if (g_chmod(expanded, 0600) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not restrict %s to the owner: %s",
                    expanded, g_strerror(errno));
        g_socket_close(socket, NULL);
        g_unlink(expanded);
        return NULL;
    }

    return g_steal_pointer(&socket);
}

/* Whether @table has @agent_id listening at @path. */
static gboolean
table_has_socket(GHashTable *table, const gchar *agent_id, const gchar *path)
{
    g_autofree gchar *expanded = NULL;
    AgentSocket *existing;

    if (agent_id == NULL || path == NULL)
        return FALSE;

    existing = g_hash_table_lookup(table, agent_id);
    if (existing == NULL)
        return FALSE;

    expanded = clawt_expand_path(path);

    return g_strcmp0(existing->path, expanded) == 0;
}

gboolean
clawt_ipc_server_has_agent_socket(ClawtIpcServer *self,
                                  const gchar    *agent_id,
                                  const gchar    *path)
{
    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), FALSE);

    return table_has_socket(self->agent_sockets, agent_id, path);
}

gboolean
clawt_ipc_server_has_read_socket(ClawtIpcServer *self,
                                 const gchar    *agent_id,
                                 const gchar    *path)
{
    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), FALSE);

    return table_has_socket(self->read_sockets, agent_id, path);
}

static guint remove_socket(ClawtIpcServer *self, const gchar *agent_id,
                           gboolean read_only);

/* The two adopt functions, which differ in the table alone. */
static gboolean
adopt_socket(ClawtIpcServer *self, const gchar *agent_id, const gchar *path,
             GSocket *socket, gboolean read_only, GError **error)
{
    GHashTable *table = read_only ? self->read_sockets : self->agent_sockets;
    g_autofree gchar *expanded = NULL;
    AgentSocket *agent_socket;
    AgentSocket *existing;

    expanded = clawt_expand_path(path);

    /*
     * Anything this agent was listening on before goes.  At the same
     * path it is the stale listener whose file this socket replaced, so
     * it is dropped without unlinking -- the path is the new socket's.
     */
    existing = g_hash_table_lookup(table, agent_id);

    if (existing != NULL) {
        if (g_strcmp0(existing->path, expanded) == 0)
            g_clear_pointer(&existing->path, g_free);
        remove_socket(self, agent_id, read_only);
    }

    agent_socket = g_new0(AgentSocket, 1);
    agent_socket->server = self;
    agent_socket->agent_id = g_strdup(agent_id);
    agent_socket->read_only = read_only;
    agent_socket->service = clawt_accept_service_new();

    /* The path is ours to unlink from here on, whatever happens next. */
    agent_socket->path = g_strdup(expanded);

    if (!g_socket_listener_add_socket(
            G_SOCKET_LISTENER(agent_socket->service), socket, NULL, error)) {
        g_prefix_error(error, "listening on %s: ", expanded);
        agent_socket_free(agent_socket);
        return FALSE;
    }

    g_signal_connect(agent_socket->service, "incoming",
                     G_CALLBACK(on_agent_incoming), agent_socket);
    clawt_accept_start(agent_socket->service, TRUE);

    g_hash_table_insert(table, g_strdup(agent_id), agent_socket);

    return TRUE;
}

gboolean
clawt_ipc_server_adopt_agent_socket(ClawtIpcServer  *self,
                                    const gchar     *agent_id,
                                    const gchar     *path,
                                    GSocket         *socket,
                                    GError         **error)
{
    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), FALSE);
    g_return_val_if_fail(agent_id != NULL && *agent_id != '\0', FALSE);
    g_return_val_if_fail(path != NULL, FALSE);
    g_return_val_if_fail(G_IS_SOCKET(socket), FALSE);

    return adopt_socket(self, agent_id, path, socket, FALSE, error);
}

gboolean
clawt_ipc_server_adopt_read_socket(ClawtIpcServer  *self,
                                   const gchar     *agent_id,
                                   const gchar     *path,
                                   GSocket         *socket,
                                   GError         **error)
{
    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), FALSE);
    g_return_val_if_fail(agent_id != NULL && *agent_id != '\0', FALSE);
    g_return_val_if_fail(path != NULL, FALSE);
    g_return_val_if_fail(G_IS_SOCKET(socket), FALSE);

    return adopt_socket(self, agent_id, path, socket, TRUE, error);
}

gboolean
clawt_ipc_server_add_agent_socket(ClawtIpcServer  *self,
                                  const gchar     *agent_id,
                                  const gchar     *path,
                                  GError         **error)
{
    g_autoptr(GSocket) socket = NULL;
    AgentSocket *existing;

    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), FALSE);
    g_return_val_if_fail(agent_id != NULL && *agent_id != '\0', FALSE);
    g_return_val_if_fail(path != NULL, FALSE);

    /*
     * Already listening there for this agent: nothing to do.  A start
     * after a crash, or a second start racing the first, must not take
     * the socket away from a box that has it bound.
     */
    if (clawt_ipc_server_has_agent_socket(self, agent_id, path))
        return TRUE;

    /* Somewhere else now (daemon.socket moved): the old one goes. */
    existing = g_hash_table_lookup(self->agent_sockets, agent_id);
    if (existing != NULL)
        clawt_ipc_server_remove_agent_socket(self, agent_id);

    socket = clawt_ipc_agent_socket_bind(path, error);
    if (socket == NULL)
        return FALSE;

    return clawt_ipc_server_adopt_agent_socket(self, agent_id, path, socket,
                                               error);
}

static guint
remove_socket(ClawtIpcServer *self, const gchar *agent_id, gboolean read_only)
{
    guint closed = 0;
    guint i;

    if (agent_id == NULL)
        return 0;

    /*
     * Its connections first, so an agent that has stopped holds nothing
     * open on the daemon.  Backwards: client_close() removes from the
     * array it is walking.
     */
    for (i = self->clients->len; i > 0; i--) {
        Client *client = g_ptr_array_index(self->clients, i - 1);

        if (client->read_only != read_only ||
            g_strcmp0(client->agent_id, agent_id) != 0)
            continue;

        client_close(client);
        closed++;
    }

    g_hash_table_remove(read_only ? self->read_sockets : self->agent_sockets,
                        agent_id);

    return closed;
}

guint
clawt_ipc_server_remove_agent_socket(ClawtIpcServer *self,
                                     const gchar    *agent_id)
{
    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), 0);

    return remove_socket(self, agent_id, FALSE);
}

guint
clawt_ipc_server_remove_read_socket(ClawtIpcServer *self,
                                    const gchar    *agent_id)
{
    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), 0);

    return remove_socket(self, agent_id, TRUE);
}

const gchar *
clawt_ipc_server_get_agent_socket(ClawtIpcServer *self,
                                  const gchar    *agent_id)
{
    AgentSocket *agent_socket;

    g_return_val_if_fail(CLAWT_IS_IPC_SERVER(self), NULL);

    if (agent_id == NULL)
        return NULL;

    agent_socket = g_hash_table_lookup(self->agent_sockets, agent_id);

    return (agent_socket != NULL) ? agent_socket->path : NULL;
}

void
clawt_ipc_server_stop(ClawtIpcServer *self)
{
    guint i;

    g_return_if_fail(CLAWT_IS_IPC_SERVER(self));

    if (self->service != NULL) {
        clawt_accept_stop(self->service);
        g_socket_listener_close(G_SOCKET_LISTENER(self->service));
        g_clear_object(&self->service);
    }

    for (i = self->clients->len; i > 0; i--)
        client_close(g_ptr_array_index(self->clients, i - 1));

    if (self->socket_path != NULL)
        g_unlink(self->socket_path);

    /* Every agent's socket goes with it: each is unlinked as it closes. */
    if (self->agent_sockets != NULL)
        g_hash_table_remove_all(self->agent_sockets);
    if (self->read_sockets != NULL)
        g_hash_table_remove_all(self->read_sockets);
}

static void
clawt_ipc_server_dispose(GObject *object)
{
    ClawtIpcServer *self = CLAWT_IPC_SERVER(object);

    /* Its data is the daemon's, which may be going too. */
    self->reply_stamp = NULL;
    self->reply_gate = NULL;
    self->reply_gate_data = NULL;

    if (self->bus != NULL && self->bus_handler != 0) {
        g_signal_handler_disconnect(self->bus, self->bus_handler);
        self->bus_handler = 0;
    }

    g_clear_object(&self->bus);

    if (self->handler_destroy != NULL && self->handler_data != NULL) {
        self->handler_destroy(self->handler_data);
        self->handler_destroy = NULL;
        self->handler_data = NULL;
    }

    if (self->agent_filter_destroy != NULL &&
        self->agent_filter_data != NULL) {
        self->agent_filter_destroy(self->agent_filter_data);
        self->agent_filter_destroy = NULL;
        self->agent_filter_data = NULL;
    }

    self->agent_filter = NULL;

    clawt_ipc_server_stop(self);

    G_OBJECT_CLASS(clawt_ipc_server_parent_class)->dispose(object);
}

static void
clawt_ipc_server_finalize(GObject *object)
{
    ClawtIpcServer *self = CLAWT_IPC_SERVER(object);

    g_clear_pointer(&self->clients, g_ptr_array_unref);
    g_clear_pointer(&self->agent_sockets, g_hash_table_unref);
    g_clear_pointer(&self->read_sockets, g_hash_table_unref);
    g_free(self->socket_path);
    g_clear_pointer(&self->listeners, g_ptr_array_unref);
    g_free(self->tcp_token);
    g_clear_object(&self->tls_loaded);
    g_free(self->tls_certificate);
    g_free(self->tls_key);
    g_clear_object(&self->devices);
    g_clear_pointer(&self->context, g_main_context_unref);

    G_OBJECT_CLASS(clawt_ipc_server_parent_class)->finalize(object);
}

static void
clawt_ipc_server_class_init(ClawtIpcServerClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = clawt_ipc_server_dispose;
    object_class->finalize = clawt_ipc_server_finalize;

    /**
     * ClawtIpcServer::client-closed:
     * @self: the server
     * @id: the connection's id, as clawt_ipc_server_get_current_client()
     *   gave it
     *
     * A connection has closed, for whatever reason: end of stream, a
     * stalled write, a full queue, a revoked device or the server
     * stopping.  Emitted once per connection, after it has left the
     * server's list, so clawt_ipc_server_client_is_open() answers
     * %FALSE for @id inside the handler.
     */
    signals[SIGNAL_CLIENT_CLOSED] =
        g_signal_new("client-closed", G_TYPE_FROM_CLASS(klass),
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
                     G_TYPE_NONE, 1, G_TYPE_UINT64);
}

static void
clawt_ipc_server_init(ClawtIpcServer *self)
{
    self->clients = g_ptr_array_new_with_free_func(client_unref);
    self->write_timeout_ms = WRITE_TIMEOUT_MS;
    self->hello_timeout_ms = HELLO_TIMEOUT_MS;
    self->max_unauthenticated = MAX_UNAUTHENTICATED_CLIENTS;
    self->max_agent_clients = AGENT_SOCKET_CLIENTS;
    self->agent_sockets = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                g_free, agent_socket_free);
    self->read_sockets = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, agent_socket_free);
}
