/*
 * web-guard.h - What a request must be before a route sees it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#ifndef CLAWT_WEB_GUARD_H
#define CLAWT_WEB_GUARD_H

#include <htmx-glib.h>

G_BEGIN_DECLS

/**
 * clawt_web_write_is_cross_site:
 * @method: the request's method
 * @sec_fetch_site: (nullable): the `Sec-Fetch-Site` header
 * @origin: (nullable): the `Origin` header
 * @referer: (nullable): the `Referer` header
 * @host: (nullable): the `Host` header
 *
 * Whether a state-changing request came from somewhere other than this
 * page, and must therefore be refused.
 *
 * There is no login here, and that is a decision: anything that can
 * reach a listed address can drive the fleet.  The trust boundary is
 * *network reachability*, and a form on any page the operator happens to
 * open quietly widens it to *anything their browser loads* -- a
 * `POST /a/x/exec` needs no reply to be read and no route to the
 * tailnet, only a tab.  So a browser's own account of where a write came
 * from is required to say "here" before it is honoured.
 *
 * Takes the header values rather than the request, so the decision can
 * be tested without standing up a server -- the shapes that matter are
 * the ones a real browser sends and a test client cannot.
 *
 * A request carrying none of the three is allowed: that is `curl`, not a
 * browser, and a browser cannot be persuaded to omit them on a
 * cross-origin write.  One that is there and names no host -- `null`, an
 * empty value, anything that does not parse -- is a browser declining to
 * say, and is refused.
 *
 * Returns: %TRUE when the request must be refused
 */
gboolean clawt_web_write_is_cross_site(HtmxMethod   method,
                                       const gchar *sec_fetch_site,
                                       const gchar *origin,
                                       const gchar *referer,
                                       const gchar *host);

/**
 * clawt_web_host_is_ours:
 * @host: (nullable): the `Host` header
 * @machine: (nullable): this machine's host name
 * @allowed: (nullable) (array zero-terminated=1): further names somebody
 *   said this server is reached by
 *
 * Whether a request was addressed to this server by a name that is this
 * server's.
 *
 * Comparing `Origin` with `Host` says that a page and the address it
 * posts to have one name; it does not say whose.  A name's owner decides
 * what it resolves to, and can change it to this machine's address while
 * the page is open -- so a page is only ours when the *name* is:
 *
 *  - an IP address, which nobody else can point anywhere;
 *  - `localhost`, or a name under it;
 *  - this machine's own name, bare, in full, as `NAME.local`, or as its
 *    tailnet name `NAME.TAILNET.ts.net`;
 *  - one of @allowed.
 *
 * The port is not compared: a tunnel or a proxy changes it.  A request
 * with no host is not ours; HTTP/1.1 requires one.
 *
 * Returns: %TRUE when the request may be answered
 */
gboolean clawt_web_host_is_ours(const gchar        *host,
                                const gchar        *machine,
                                const gchar *const *allowed);

/**
 * clawt_web_guard_install:
 * @server: the server, before it listens
 * @machine: (nullable): this machine's host name
 * @allowed: (nullable) (array zero-terminated=1): further names it is
 *   reached by
 *
 * Puts the three rules every request is held to in front of the routes:
 * it was addressed to us (clawt_web_host_is_ours()), a write came from
 * our own page (clawt_web_write_is_cross_site()), and nobody else's page
 * may draw ours inside it.  It also has our pages send their origin when
 * they post to us, which the second rule depends on.
 *
 * The second rule is about methods, so a route that changes something is
 * a POST.  A GET that acts is behind none of this.
 *
 * One gate, rather than a check in each of the sixty handlers that
 * change something -- the count is why: a rule applied at sixty call
 * sites is a rule about fifty-nine of them, and the sixty-first is added
 * by somebody who never read this file.
 */
void clawt_web_guard_install(HtmxServer         *server,
                             const gchar        *machine,
                             const gchar *const *allowed);

G_END_DECLS

#endif /* CLAWT_WEB_GUARD_H */
