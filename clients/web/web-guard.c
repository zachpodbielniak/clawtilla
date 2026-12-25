/*
 * web-guard.c - What a request must be before a route sees it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * There is no login here: reaching a listed address is the whole of the
 * permission.  That is a decision about the network, and a browser
 * quietly turns it into a decision about every page the operator has
 * open -- a `POST /a/<id>/exec` runs a command in an agent's computer
 * and needs no reply to be read, so nothing about it is visible to the
 * person it happens to.  These rules keep it a decision about the
 * network.
 */

#include "web-guard.h"

#include <string.h>

/* ── Where a write came from ────────────────────────────────── */

/*
 * "host:port", from a URL or from a Host header.
 *
 * Both are parsed the same way so the comparison is between two things of
 * the same shape.  A bare `Host` is not a URL, so it is given a scheme to
 * make one -- which also gets the bracket form of an IPv6 address right,
 * where splitting on the last colon does not.
 */
static gchar *
authority_of(const gchar *value, gboolean is_url)
{
    g_autofree gchar *url = NULL;
    g_autofree gchar *host = NULL;
    gint port = -1;

    if (value == NULL || *value == '\0')
        return NULL;

    url = is_url ? g_strdup(value) : g_strconcat("http://", value, NULL);

    if (!g_uri_split_network(url, G_URI_FLAGS_NONE, NULL, &host, &port, NULL))
        return NULL;

    if (host == NULL || *host == '\0')
        return NULL;

    if (port < 0)
        return g_ascii_strdown(host, -1);

    {
        g_autofree gchar *lowered = g_ascii_strdown(host, -1);

        return g_strdup_printf("%s:%d", lowered, port);
    }
}

/*
 * Whether @source, an `Origin` or a `Referer` the request did carry, is a
 * page of ours.
 *
 * One that names no host is not.  "null" is what a browser sends for a
 * page whose origin it will not say -- a sandboxed frame, a document that
 * asked for no referrer -- and that is an answer, not a missing header.
 * Only something that is no browser sends nothing at all.
 */
static gboolean
source_is_ours(const gchar *source, const gchar *mine)
{
    g_autofree gchar *theirs = authority_of(source, TRUE);

    return theirs != NULL && g_strcmp0(mine, theirs) == 0;
}

gboolean
clawt_web_write_is_cross_site(HtmxMethod   method,
                              const gchar *sec_fetch_site,
                              const gchar *origin,
                              const gchar *referer,
                              const gchar *host)
{
    g_autofree gchar *mine = NULL;

    /*
     * A read changes nothing, and refusing one would break every link
     * anybody has ever sent somebody else.
     */
    if (method == HTMX_METHOD_GET)
        return FALSE;

    /*
     * The browser's own answer, when it gives one, which it does only
     * for https and loopback: a page on the tailnet address over plain
     * http is judged by the two headers below.  "none" is a request the
     * person started themselves.  They can start one again that a page
     * started first, so it is still asked where it came from.
     */
    if (sec_fetch_site != NULL && *sec_fetch_site != '\0') {
        if (g_ascii_strcasecmp(sec_fetch_site, "same-origin") == 0)
            return FALSE;
        if (g_ascii_strcasecmp(sec_fetch_site, "none") != 0)
            return TRUE;
    }

    mine = authority_of(host, FALSE);

    /*
     * Without a Host there is nothing to compare against, and a write
     * whose destination cannot be established is refused rather than
     * guessed at.  HTTP/1.1 requires the header.
     */
    if (mine == NULL)
        return TRUE;

    /*
     * Origin is sent on every cross-origin write, including the form
     * post that has no preflight; Referer is the fallback for the older
     * browser that sends neither of the other two.  A header that is
     * there decides, whether or not it can be read: falling through to
     * the next one, or to "not a browser", is how an unreadable answer
     * becomes a yes.
     */
    if (origin != NULL)
        return !source_is_ours(origin, mine);

    if (referer != NULL)
        return !source_is_ours(referer, mine);

    return FALSE;
}

/* ── Whose name a request was sent to ────────────────────────────── */

/* Just the host of a `Host` header, lower-cased, no port, no last dot. */
static gchar *
host_name_of(const gchar *value)
{
    g_autofree gchar *url = NULL;
    g_autofree gchar *host = NULL;
    gsize length;

    if (value == NULL || *value == '\0')
        return NULL;

    url = g_strconcat("http://", value, NULL);

    if (!g_uri_split_network(url, G_URI_FLAGS_NONE, NULL, &host, NULL, NULL) ||
        host == NULL)
        return NULL;

    length = strlen(host);

    if (length > 0 && host[length - 1] == '.')
        host[length - 1] = '\0';

    return (*host != '\0') ? g_ascii_strdown(host, -1) : NULL;
}

gboolean
clawt_web_host_is_ours(const gchar        *host,
                       const gchar        *machine,
                       const gchar *const *allowed)
{
    g_autofree gchar *name = host_name_of(host);
    guint i;

    if (name == NULL)
        return FALSE;

    if (g_hostname_is_ip_address(name))
        return TRUE;

    if (g_strcmp0(name, "localhost") == 0 ||
        g_str_has_suffix(name, ".localhost"))
        return TRUE;

    for (i = 0; allowed != NULL && allowed[i] != NULL; i++) {
        g_autofree gchar *one = host_name_of(allowed[i]);

        if (one != NULL && g_strcmp0(name, one) == 0)
            return TRUE;
    }

    if (machine != NULL && *machine != '\0') {
        g_autofree gchar *full = g_ascii_strdown(machine, -1);
        g_autofree gchar *bare = g_strndup(full, strcspn(full, "."));
        gsize length = strlen(bare);

        if (g_strcmp0(name, full) == 0 || g_strcmp0(name, bare) == 0)
            return TRUE;

        /* mDNS, and the tailnet's own names; nobody else hands out either */
        if (length > 0 && g_str_has_prefix(name, bare) &&
            name[length] == '.' &&
            (g_strcmp0(name + length, ".local") == 0 ||
             g_str_has_suffix(name + length, ".ts.net")))
            return TRUE;
    }

    return FALSE;
}

/* ── The gate ────────────────────────────────────────────────────── */

typedef struct {
    gchar *machine;
    GStrv  allowed;
} Guard;

static void
guard_free(gpointer data)
{
    Guard *guard = data;

    g_free(guard->machine);
    g_strfreev(guard->allowed);
    g_free(guard);
}

static void
refuse(HtmxContext *context, const gchar *why)
{
    /* htmx_context_set_response() takes it. */
    HtmxResponse *response = htmx_response_new();

    htmx_response_set_status(response, SOUP_STATUS_FORBIDDEN);
    htmx_response_set_content_type(response, "text/plain; charset=utf-8");
    htmx_response_set_content(response, why);
    htmx_context_set_response(context, response);
}

static void
guard_request(HtmxContext *context, HtmxMiddlewareNext next,
              gpointer next_data, gpointer user_data)
{
    Guard *guard = user_data;
    HtmxRequest *request = htmx_context_get_request(context);
    SoupServerMessage *message = htmx_request_get_message(request);
    SoupMessageHeaders *headers =
        soup_server_message_get_request_headers(message);
    SoupMessageHeaders *answer =
        soup_server_message_get_response_headers(message);
    const gchar *host = soup_message_headers_get_one(headers, "Host");

    /*
     * On the message rather than on the response, so a stream, a file and
     * a refusal carry them as well as a page.  A handler that sends a
     * policy of its own replaces the second; the first still holds.
     *
     * No page here frames a URL.  The one frame there is, an MCP app's
     * view, is written into the page (`srcdoc`), which `frame-src` does
     * not govern; what it does govern is where that frame can then take
     * itself.  The view's own policy limits what it may fetch and says
     * nothing about navigating, so a view could carry what it was handed
     * to an address nobody approved simply by going there.
     */
    soup_message_headers_replace(answer, "X-Frame-Options", "DENY");
    soup_message_headers_replace(answer, "Content-Security-Policy",
                                 "frame-ancestors 'none'; frame-src 'none'");

    /*
     * Our own pages must say where they are when they post back here: a
     * page that sends no referrer posts with `Origin: null`, which the
     * rule below refuses.  Said rather than left to the browser's
     * default, which the person can change.  Nobody else is told which
     * agent or room a link was followed from.
     */
    soup_message_headers_replace(answer, "Referrer-Policy", "same-origin");

    /* Reads as well as writes: a page that can read this one has it all. */
    if (!clawt_web_host_is_ours(host, guard->machine,
                                (const gchar *const *)guard->allowed)) {
        refuse(context,
               "clawtilla-web does not answer to this name.\n"
               "Use this machine's address or its own host name, or start "
               "it with --allow-host NAME.\n");
        return;
    }

    if (clawt_web_write_is_cross_site(
            htmx_request_get_method(request),
            soup_message_headers_get_one(headers, "Sec-Fetch-Site"),
            soup_message_headers_get_one(headers, "Origin"),
            soup_message_headers_get_one(headers, "Referer"), host)) {
        refuse(context,
               "This page does not accept requests from other sites.\n");
        return;
    }

    next(context, next_data);
}

void
clawt_web_guard_install(HtmxServer *server, const gchar *machine,
                        const gchar *const *allowed)
{
    Guard *guard;

    g_return_if_fail(HTMX_IS_SERVER(server));

    guard = g_new0(Guard, 1);
    guard->machine = g_strdup(machine);
    guard->allowed = g_strdupv((gchar **)allowed);
    htmx_server_use(server, guard_request, guard, guard_free);
}
