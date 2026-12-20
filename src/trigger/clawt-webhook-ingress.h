/*
 * clawt-webhook-ingress.h - The one door a forge may knock on
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Its own #SoupServer on its own port, serving exactly two paths:
 *
 *   GET  /health          so a tunnel or a monitor can see it is up
 *   POST /hooks/<endpoint> a delivery
 *
 * Nothing else.  Not the IPC surface, not a static route, not a
 * directory listing -- so putting this behind a tunnel exposes the
 * ability to deliver an event to a trigger somebody registered, and
 * nothing else about the machine.
 *
 * It binds where `clawtilla-web` binds: the loopback, plus the tailnet
 * address when there is one.  A machine with no tailnet gets the
 * loopback alone rather than every interface -- widening the audience
 * because an address was missing is the opposite of what somebody would
 * want, and this is the listener where it would matter most.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>

#include "clawt-types.h"
#include "trigger/clawt-trigger-provider.h"

G_BEGIN_DECLS

/**
 * ClawtWebhookRoute:
 * @CLAWT_WEBHOOK_ROUTE_HEALTH: `GET /health`
 * @CLAWT_WEBHOOK_ROUTE_DELIVERY: `POST /hooks/<endpoint>`
 * @CLAWT_WEBHOOK_ROUTE_WRONG_METHOD: the right path, the wrong verb
 * @CLAWT_WEBHOOK_ROUTE_NONE: anything else
 * @CLAWT_WEBHOOK_ROUTE_GROK_REPORT: `POST /grok/<job>`, a Grok bot
 *   reporting one job (since 0.10.0)
 * @CLAWT_WEBHOOK_ROUTE_GROK_MCP: `POST /mcp/grok`, a Grok bot's MCP
 *   connection (since 0.10.0)
 *
 * What a request is, before anything is read from it.
 */
typedef enum {
    CLAWT_WEBHOOK_ROUTE_NONE = 0,
    CLAWT_WEBHOOK_ROUTE_HEALTH,
    CLAWT_WEBHOOK_ROUTE_DELIVERY,
    CLAWT_WEBHOOK_ROUTE_WRONG_METHOD,
    CLAWT_WEBHOOK_ROUTE_GROK_REPORT,
    CLAWT_WEBHOOK_ROUTE_GROK_MCP
} ClawtWebhookRoute;

/**
 * clawt_webhook_route:
 * @method: the HTTP method
 * @path: the request path
 * @out_endpoint: (out) (optional) (transfer none) (nullable): where the
 *   endpoint id begins inside @path, for a delivery
 *
 * Decides what a request is, from the path and method alone.
 *
 * Separated from the server so that "what does this listener serve" is
 * answerable without opening a port -- which is the one question about
 * this file worth being sure of, and the one a test that needs a socket
 * would have to be skipped for.
 *
 * Four things are served: the health line, trigger deliveries, and a
 * Grok bot's report and MCP connection. Anything else is
 * %CLAWT_WEBHOOK_ROUTE_NONE, including a path *under* an endpoint: a
 * `/hooks/<id>/anything` or `/grok/<id>/anything` that reached a lookup
 * would hand it a shape nothing downstream expects.  For a Grok report
 * @out_endpoint is the job id.
 *
 * Returns: what the request is
 */
ClawtWebhookRoute clawt_webhook_route(const gchar  *method,
                                      const gchar  *path,
                                      const gchar **out_endpoint);

/**
 * ClawtWebhookDeliverFunc:
 * @endpoint: the endpoint id from the path
 * @headers: (element-type utf8 utf8): the request's headers, names lowercased
 * @presented: (nullable): a secret carried in the URL's `token` parameter
 * @body: (array length=body_length): the raw body, exactly as it arrived
 * @body_length: how many bytes of @body
 * @user_data: data passed to clawt_webhook_ingress_set_deliver_func()
 * @out_status: (out): the HTTP status to answer with
 *
 * Handles one delivery.
 *
 * The ingress knows about sockets and nothing about triggers, which is
 * what makes "does this endpoint authenticate" answerable without
 * opening a port. Everything the callback needs is here: the raw bytes,
 * because a re-serialised body has a different digest, and the headers,
 * because that is where every forge puts its signature.
 *
 * @presented is the other half of that -- a sender that cannot set a
 * header at all. podomation's webhook module is the worked example: its
 * `post()` takes a URL and nothing else, so a recipe that assumed a
 * bearer token or an HMAC would authenticate nothing. Whether it is
 * *accepted* is not the ingress's decision; it hands it on and
 * clawt_trigger_verify_url_secret() answers, because only the trigger
 * knows which provider it named and a forge must go on proving it can
 * sign.
 *
 * Returns: (transfer full) (nullable): a short body for the response
 */
typedef gchar *(*ClawtWebhookDeliverFunc)(const gchar  *endpoint,
                                          GHashTable   *headers,
                                          const gchar  *presented,
                                          const guchar *body,
                                          gsize         body_length,
                                          gpointer      user_data,
                                          guint        *out_status);

/**
 * ClawtWebhookDeliverAsyncFunc:
 * @endpoint: the endpoint the delivery arrived at
 * @headers: (transfer full) (element-type utf8 utf8): the request's
 *   headers, names lowercased
 * @presented: (nullable): the `token` query parameter, if any
 * @body: (transfer full): the raw body
 * @message: (transfer full): the paused SoupServerMessage, as a gpointer
 *   so this header does not depend on libsoup
 * @user_data: data passed to clawt_webhook_ingress_set_deliver_async_func()
 *
 * A delivery answered later: the func owns @headers, @body and @message,
 * and ends with clawt_webhook_ingress_answer().  For a receiver whose
 * checks wait -- a trigger secret that is a command (VENTURE #771).
 *
 * Since: 0.96.0
 */
typedef void (*ClawtWebhookDeliverAsyncFunc)(const gchar *endpoint,
                                             GHashTable  *headers,
                                             const gchar *presented,
                                             GBytes      *body,
                                             gpointer     message,
                                             gpointer     user_data);

/**
 * ClawtWebhookGrokFunc:
 * @route: %CLAWT_WEBHOOK_ROUTE_GROK_REPORT or %CLAWT_WEBHOOK_ROUTE_GROK_MCP
 * @job_id: (nullable): the job, for a report
 * @headers: (element-type utf8 utf8): the request's headers, names lowercased
 * @body: (array length=body_length): the raw body
 * @body_length: how many bytes of @body
 * @user_data: data passed to clawt_webhook_ingress_set_grok_func()
 * @out_status: (out): the HTTP status to answer with
 * @out_content_type: (out) (transfer none): the response's type
 *
 * Handles what a Grok bot sends back.  On the same listener as trigger
 * deliveries because the bot reaches it the same way, over the tailnet,
 * and a second port would be a second thing to bind, allow through an
 * ACL and forget.
 *
 * Returns: (transfer full) (nullable): the response body
 */
typedef gchar *(*ClawtWebhookGrokFunc)(ClawtWebhookRoute   route,
                                       const gchar        *job_id,
                                       GHashTable         *headers,
                                       const guchar       *body,
                                       gsize               body_length,
                                       gpointer            user_data,
                                       guint              *out_status,
                                       const gchar       **out_content_type);

/**
 * ClawtWebhookGrokReportFunc:
 * @route: %CLAWT_WEBHOOK_ROUTE_GROK_REPORT or %CLAWT_WEBHOOK_ROUTE_GROK_MCP
 * @job_id: (nullable): the job, for a report
 * @headers: (transfer full) (element-type utf8 utf8): the request headers
 * @body: (transfer full) (nullable): the raw body
 * @message: (transfer full): the paused SoupServerMessage, as a gpointer
 *   so this header does not depend on libsoup
 * @user_data: data passed to clawt_webhook_ingress_set_grok_report_func()
 *
 * Handles a Grok request off the loop.  The ingress has paused @message.
 * This func owns @headers, @body and @message: it sets the response and
 * unpauses.  Both routes come here when it is set; since VENTURE #374
 * that includes `/mcp/grok`, whose key check and store calls wait too.
 *
 * Since: 0.86
 */
typedef void (*ClawtWebhookGrokReportFunc)(ClawtWebhookRoute  route,
                                           const gchar       *job_id,
                                           GHashTable        *headers,
                                           GBytes            *body,
                                           gpointer           message,
                                           gpointer           user_data);

#define CLAWT_TYPE_WEBHOOK_INGRESS (clawt_webhook_ingress_get_type())

G_DECLARE_FINAL_TYPE(ClawtWebhookIngress, clawt_webhook_ingress,
                     CLAWT, WEBHOOK_INGRESS, GObject)

/**
 * clawt_webhook_ingress_new:
 * @port: the port to listen on
 * @max_body_bytes: the largest delivery that will be read
 *
 * Returns: (transfer full): a new #ClawtWebhookIngress, not yet listening
 */
ClawtWebhookIngress *clawt_webhook_ingress_new(guint16 port,
                                               gsize   max_body_bytes);

/**
 * clawt_webhook_ingress_set_deliver_func:
 * @self: a #ClawtWebhookIngress
 * @func: (scope forever): what to do with a delivery
 * @user_data: data for @func
 *
 * Set once, by the daemon, and never replaced -- hence `forever`.
 */
void clawt_webhook_ingress_set_deliver_func(ClawtWebhookIngress     *self,
                                            ClawtWebhookDeliverFunc  func,
                                            gpointer                 user_data);

/**
 * clawt_webhook_ingress_set_deliver_async_func:
 * @self: a #ClawtWebhookIngress
 * @func: (scope forever) (nullable): what to do with a delivery, later
 * @user_data: data for @func
 *
 * When set, a delivery is paused and handed here instead of the
 * #ClawtWebhookDeliverFunc.
 *
 * Since: 0.96.0
 */
void clawt_webhook_ingress_set_deliver_async_func(ClawtWebhookIngress          *self,
                                                  ClawtWebhookDeliverAsyncFunc  func,
                                                  gpointer                      user_data);

/**
 * clawt_webhook_ingress_answer:
 * @message: the paused message a #ClawtWebhookDeliverAsyncFunc was given
 * @status: the HTTP status
 * @text: (nullable): a short body
 *
 * Answers, unpauses and releases @message.
 *
 * Since: 0.96.0
 */
void clawt_webhook_ingress_answer(gpointer     message,
                                  guint        status,
                                  const gchar *text);

/**
 * clawt_webhook_ingress_set_grok_func:
 * @self: a #ClawtWebhookIngress
 * @func: (scope forever) (nullable): what to do with a Grok bot's request
 * @user_data: data for @func
 *
 * Unset, the two Grok routes answer 503.
 */
void clawt_webhook_ingress_set_grok_func(ClawtWebhookIngress  *self,
                                         ClawtWebhookGrokFunc  func,
                                         gpointer              user_data);

/**
 * clawt_webhook_ingress_set_grok_report_func:
 * @self: a #ClawtWebhookIngress
 * @func: (scope forever) (nullable): what to do with a Grok report
 * @user_data: data for @func
 *
 * When set, `POST /grok/<job>` and `POST /mcp/grok` are paused and
 * handed here instead of #ClawtWebhookGrokFunc.  Unset, both use that
 * synchronous func.
 *
 * Since: 0.86
 */
void clawt_webhook_ingress_set_grok_report_func(
    ClawtWebhookIngress       *self,
    ClawtWebhookGrokReportFunc func,
    gpointer                   user_data);

/**
 * clawt_webhook_ingress_is_on_tailnet:
 * @self: a #ClawtWebhookIngress
 *
 * Whether it actually bound a tailnet address -- the answer a Grok job
 * needs before it hands a bot a callback address, read from what bound
 * rather than from the configuration that asked.
 *
 * Returns: %TRUE when listening on a tailnet address
 */
gboolean clawt_webhook_ingress_is_on_tailnet(ClawtWebhookIngress *self);

/**
 * clawt_webhook_ingress_start:
 * @self: a #ClawtWebhookIngress
 * @tailnet: whether to also bind this machine's tailnet address
 * @error: (out) (optional): return location for a #GError
 *
 * Binds and begins listening.
 *
 * The loopback is an address somebody asked for by turning the receiver
 * on, so failing to bind it is an error. The tailnet address is one
 * clawtilla chose, so failing to bind that is a warning: somebody else
 * holding the port on the tailnet is a reason not to be reachable from a
 * laptop, and not a reason to refuse to run at all.
 *
 * Returns: %TRUE if anything is listening
 */
gboolean clawt_webhook_ingress_start(ClawtWebhookIngress  *self,
                                     gboolean              tailnet,
                                     GError              **error);

void clawt_webhook_ingress_stop(ClawtWebhookIngress *self);

/**
 * clawt_webhook_ingress_get_addresses:
 * @self: a #ClawtWebhookIngress
 *
 * What it is actually listening on, rather than what it was asked for.
 *
 * A convenience address whose bind failed is exactly the interesting
 * case, and reporting the request would say it was reachable there.
 *
 * Returns: (transfer none) (element-type utf8): the addresses
 */
GPtrArray *clawt_webhook_ingress_get_addresses(ClawtWebhookIngress *self);

/**
 * clawt_webhook_ingress_get_port:
 * @self: a #ClawtWebhookIngress
 *
 * Returns: the port it listens on
 */
guint16 clawt_webhook_ingress_get_port(ClawtWebhookIngress *self);

G_END_DECLS
