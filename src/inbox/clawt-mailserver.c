/*
 * clawt-mailserver.c - The fleet's Stalwart: its container and its admin
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "inbox/clawt-mailserver.h"
#include "inbox/clawt-inbox-backend.h"
#include "inbox/clawt-inbox-jmap.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <string.h>

#define STALWART_JMAP  "urn:stalwart:jmap"
#define JMAP_CORE      "urn:ietf:params:jmap:core"

/* ── Configuration ───────────────────────────────────────────────── */

ClawtMailServerMode
clawt_mailserver_get_mode(
	ClawtConfig *config
){
	const gchar *nick;
	gint mode = CLAWT_MAIL_SERVER_OFF;

	g_return_val_if_fail(CLAWT_IS_CONFIG(config), CLAWT_MAIL_SERVER_OFF);

	nick = clawt_config_get_string(config, "mailserver.mode");
	if (nick != NULL && !clawt_enum_from_nick(CLAWT_TYPE_MAIL_SERVER_MODE, nick,
	                                          &mode))
		mode = CLAWT_MAIL_SERVER_OFF;

	return (ClawtMailServerMode)mode;
}

gchar *
clawt_mailserver_get_image(
	ClawtConfig *config
){
	const gchar *image = clawt_config_get_string(config, "mailserver.image");

	return g_strdup(image != NULL && *image != '\0'
	                ? image : CLAWT_MAILSERVER_DEFAULT_IMAGE);
}

gchar *
clawt_mailserver_dir(
	const gchar *state_dir
){
	g_return_val_if_fail(state_dir != NULL, NULL);
	return g_build_filename(state_dir, "mailserver", NULL);
}

/* ── State ───────────────────────────────────────────────────────── */

static gchar *
password_path(
	const gchar *state_dir
){
	g_autofree gchar *dir = clawt_mailserver_dir(state_dir);

	return g_build_filename(dir, "admin-password", NULL);
}

gchar *
clawt_mailserver_generate_password(
	GError **error
){
	g_autofree gchar *token = clawt_generate_token(error);

	if (token == NULL)
		return NULL;

	/*
	 * Hex alone is lower-case letters and digits; the suffix is for a
	 * strength rule that wants a capital and a symbol, and adds nothing
	 * the 128 random bits do not already have.
	 */
	return g_strconcat(token, "-Cl1", NULL);
}

/*
 * The administrator password: kept if it is there, made from the
 * kernel if not, 0600 either way.  Never regenerated -- the running
 * server knows it as its recovery administrator, and a new one would
 * lock clawtilla out of the server it is supposed to run.
 */
static gboolean
ensure_password(
	const gchar  *state_dir,
	GError      **error
){
	g_autofree gchar *dir = clawt_mailserver_dir(state_dir);
	g_autofree gchar *path = password_path(state_dir);
	g_autofree gchar *value = NULL;

	if (!clawt_ensure_dir(dir, 0700, error))
		return FALSE;

	/*
	 * The two the container writes: its user is another uid in podman's
	 * namespace, so they are open to it, and the 0700 above is what keeps
	 * everybody else on the machine out.
	 */
	{
		const gchar *const inner[] = { "etc", "data", NULL };
		guint i;

		for (i = 0; inner[i] != NULL; i++) {
			g_autofree gchar *sub = g_build_filename(dir, inner[i], NULL);

			if (g_mkdir_with_parents(sub, 0777) != 0 || g_chmod(sub, 0777) != 0) {
				gint saved = errno;

				g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
				            "cannot make %s: %s", sub, g_strerror(saved));
				return FALSE;
			}
		}
	}

	if (g_file_test(path, G_FILE_TEST_EXISTS)) {
		if (g_chmod(path, 0600) != 0) {
			gint saved = errno;

			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			            "cannot make %s private: %s", path, g_strerror(saved));
			return FALSE;
		}
		return TRUE;
	}

	value = clawt_mailserver_generate_password(error);
	if (value == NULL)
		return FALSE;

	return g_file_set_contents_full(path, value, -1,
	                                G_FILE_SET_CONTENTS_CONSISTENT, 0600, error);
}

gchar *
clawt_mailserver_admin_password(
	const gchar  *state_dir,
	GError      **error
){
	g_autofree gchar *path = password_path(state_dir);
	gchar *value = NULL;

	if (!g_file_get_contents(path, &value, NULL, error))
		return NULL;

	return g_strstrip(value);
}

/* ── The container ───────────────────────────────────────────────── */

static gboolean
check_port(
	ClawtConfig  *config,
	const gchar  *key,
	GError      **error
){
	gint64 port = clawt_config_get_int(config, key);

	if (port >= 1 && port <= 65535)
		return TRUE;

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
	            "%s is %" G_GINT64_FORMAT "; a port is 1 to 65535", key, port);
	return FALSE;
}

/* libpod's port mappings, on the configured bind, never every address. */
static gchar *
ports_json(
	ClawtConfig *config
){
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonNode) root = NULL;
	const gchar *bind = clawt_config_get_string(config, "mailserver.bind");
	const gchar *host_ip = bind != NULL && *bind != '\0' ? bind : "127.0.0.1";
	const struct {
		const gchar *key;
		gint64       inside;
	} ports[] = {
		{ "mailserver.http_port", 8080 },
		{ "mailserver.smtp_port", 25 },
	};
	guint i;

	json_builder_begin_array(builder);
	for (i = 0; i < G_N_ELEMENTS(ports); i++) {
		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "host_ip");
		json_builder_add_string_value(builder, host_ip);
		json_builder_set_member_name(builder, "host_port");
		json_builder_add_int_value(builder,
		                           clawt_config_get_int(config, ports[i].key));
		json_builder_set_member_name(builder, "container_port");
		json_builder_add_int_value(builder, ports[i].inside);
		json_builder_set_member_name(builder, "protocol");
		json_builder_add_string_value(builder, "tcp");
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);
	root = json_builder_get_root(builder);

	return json_to_string(root, FALSE);
}

static void
add_bind(
	ClawtBrokerContainerSpec *spec,
	const gchar              *source,
	const gchar              *target
){
	ClawtMount *mount = clawt_mount_new(source, target);

	clawt_mount_set_mount_type(mount, CLAWT_MOUNT_BIND);
	clawt_mount_set_mode(mount, CLAWT_MOUNT_MODE_RW);
	/* private: nothing else shares these, and unlabelled reads as denied */
	clawt_mount_set_relabel(mount, CLAWT_RELABEL_PRIVATE);
	g_ptr_array_add(spec->mounts, mount);
}

GPtrArray *
clawt_mailserver_build_spec(
	ClawtConfig  *config,
	const gchar  *state_dir,
	GError      **error
){
	g_autoptr(GPtrArray) out = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_broker_container_spec_free);
	g_autofree gchar *image = clawt_mailserver_get_image(config);
	g_autofree gchar *password = NULL;
	g_autofree gchar *recovery = NULL;
	ClawtBrokerContainerSpec *spec;
	const gchar *relay_host;

	if (!clawt_broker_check_image(image, error) ||
	    !check_port(config, "mailserver.http_port", error) ||
	    !check_port(config, "mailserver.smtp_port", error))
		return NULL;

	password = clawt_mailserver_admin_password(state_dir, error);
	if (password == NULL)
		return NULL;

	spec = g_new0(ClawtBrokerContainerSpec, 1);
	spec->name = g_strdup(CLAWT_MAILSERVER_CONTAINER);
	spec->image = g_strdup(image);
	spec->env = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	spec->mounts = g_ptr_array_new_with_free_func((GDestroyNotify)clawt_mount_free);
	spec->ports = ports_json(config);

	/*
	 * The image's own arguments: a container computer otherwise runs
	 * `sleep infinity`, which Stalwart's entrypoint takes as its argv,
	 * prints its usage for and exits 0 -- a clean exit, restarted five
	 * times and then failed, with nothing in the log to say why.
	 */
	spec->command = g_strdup("[\"--config\", \"/etc/stalwart/config.json\"]");

	/*
	 * The recovery administrator: an admin in bootstrap mode and after,
	 * which is how clawtilla finishes first-run setup and then makes
	 * accounts without ever reading Stalwart's own generated password.
	 */
	recovery = g_strconcat("admin:", password, NULL);
	g_hash_table_replace(spec->env, g_strdup("STALWART_RECOVERY_ADMIN"),
	                     g_steal_pointer(&recovery));

	relay_host = clawt_config_get_string(config, "mailserver.relay_host");
	if (relay_host != NULL && *relay_host != '\0') {
		g_autoptr(ClawtSecretRef) ref = clawt_config_get_secret(
			config, "mailserver.relay_password");

		/*
		 * A placeholder, filled by the broker with the value it resolved
		 * on a worker before the build (the flavour's secret_key): a
		 * `command:` password resolved here held the daemon's loop for
		 * the command's whole timeout (VENTURE #907 item 3).
		 */
		if (ref != NULL)
			g_hash_table_replace(spec->env, g_strdup("CLAWT_RELAY_PASSWORD"),
			                     g_strdup(""));
	}

	{
		g_autofree gchar *dir = clawt_mailserver_dir(state_dir);
		g_autofree gchar *etc = g_build_filename(dir, "etc", NULL);
		g_autofree gchar *data = g_build_filename(dir, "data", NULL);

		add_bind(spec, etc, "/etc/stalwart");
		add_bind(spec, data, "/var/lib/stalwart");
	}

	g_ptr_array_add(out, spec);
	return g_steal_pointer(&out);
}

static gboolean
flavour_enabled(
	ClawtConfig *config
){
	return clawt_mailserver_get_mode(config) == CLAWT_MAIL_SERVER_MANAGED;
}

static const gchar *
flavour_label(
	ClawtConfig *config
){
	(void)config;
	return "Stalwart";
}

static gboolean
flavour_prepare(
	ClawtConfig  *config,
	const gchar  *state_dir,
	GError      **error
){
	(void)config;
	return ensure_password(state_dir, error);
}

static gchar *
flavour_health_url(
	ClawtConfig *config
){
	g_autofree gchar *host = clawt_broker_dial_host(
		clawt_config_get_string(config, "mailserver.bind"));

	/* answers in bootstrap mode too: it is the process that is checked */
	return g_strdup_printf("http://%s:%" G_GINT64_FORMAT "/healthz/live", host,
	                       clawt_config_get_int(config, "mailserver.http_port"));
}

static const ClawtBrokerFlavour mailserver_flavour = {
	flavour_enabled,
	flavour_label,
	flavour_prepare,
	clawt_mailserver_build_spec,
	flavour_health_url,
	"mailserver.connection",
	"mailserver.restart",
	"mailserver.relay_password",
	"CLAWT_RELAY_PASSWORD"
};

const ClawtBrokerFlavour *
clawt_mailserver_flavour(
	void
){
	return &mailserver_flavour;
}

/* ── Administration over JMAP ────────────────────────────────────── */

typedef struct _Admin Admin;
typedef void (*AdminStep)(Admin *admin, JsonNode *reply);

struct _Admin {
	GTask       *task;
	SoupSession *session;
	gchar       *base;
	gchar       *authorization;
	gchar       *api;
	gchar       *account;
	AdminStep    next;

	/* configure */
	gchar       *domain;
	gchar       *hostname;
	gchar       *relay_host;
	gint64       relay_port;
	gchar       *relay_username;
	gchar       *relay_secret_env;
	gchar       *relay_id;      /* our route on the server, being removed */
	gboolean     needs_restart;

	/* create_account */
	gchar       *name;
	gchar       *password;
	gchar       *address;

	/* dns */
	gchar       *zone;
};

static void
admin_free(
	gpointer data
){
	Admin *admin = data;

	g_clear_object(&admin->session);
	g_free(admin->base);
	if (admin->authorization != NULL)
		memset(admin->authorization, 0, strlen(admin->authorization));
	g_free(admin->authorization);
	g_free(admin->api);
	g_free(admin->account);
	g_free(admin->domain);
	g_free(admin->hostname);
	g_free(admin->relay_host);
	g_free(admin->relay_username);
	g_free(admin->relay_secret_env);
	g_free(admin->relay_id);
	g_free(admin->name);
	if (admin->password != NULL)
		memset(admin->password, 0, strlen(admin->password));
	g_free(admin->password);
	g_free(admin->address);
	g_free(admin->zone);
	g_free(admin);
}

/* Ends the admin task with @error; the task data frees the rest. */
static void
admin_fail(
	Admin  *admin,
	GError *error
){
	GTask *task = admin->task;

	g_task_return_error(task, error);
	g_object_unref(task);
}

static void
admin_done(
	Admin *admin
){
	GTask *task = admin->task;

	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

static const gchar *
string_member(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = object != NULL ? json_object_get_member(object, name) : NULL;

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;
	return json_node_get_string(node);
}

/* The arguments answering @call_id, or an error naming the refusal. */
static JsonObject *
response_for(
	JsonNode     *root,
	const gchar  *call_id,
	GError      **error
){
	JsonNode *member = root != NULL && JSON_NODE_HOLDS_OBJECT(root)
		? json_object_get_member(json_node_get_object(root), "methodResponses")
		: NULL;
	JsonArray *responses;
	guint i;

	if (member == NULL || !JSON_NODE_HOLDS_ARRAY(member)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "Stalwart's reply had no methodResponses");
		return NULL;
	}

	responses = json_node_get_array(member);
	for (i = 0; i < json_array_get_length(responses); i++) {
		JsonNode *element = json_array_get_element(responses, i);
		JsonArray *response;
		JsonNode *arguments;

		if (!JSON_NODE_HOLDS_ARRAY(element))
			continue;
		response = json_node_get_array(element);
		if (json_array_get_length(response) < 3 ||
		    g_strcmp0(json_array_get_string_element(response, 2), call_id) != 0)
			continue;

		arguments = json_array_get_element(response, 1);
		if (!JSON_NODE_HOLDS_OBJECT(arguments))
			break;
		if (g_strcmp0(json_array_get_string_element(response, 0), "error") == 0) {
			JsonObject *problem = json_node_get_object(arguments);

			g_set_error(error, CLAWT_ERROR,
			            g_strcmp0(string_member(problem, "type"), "forbidden") == 0
			            ? CLAWT_ERROR_PERMISSION_DENIED : CLAWT_ERROR_FAILED,
			            "Stalwart refused %s: %s%s%s", call_id,
			            string_member(problem, "type") != NULL
			            ? string_member(problem, "type") : "error",
			            string_member(problem, "description") != NULL ? " -- " : "",
			            string_member(problem, "description") != NULL
			            ? string_member(problem, "description") : "");
			return NULL;
		}
		return json_node_get_object(arguments);
	}

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
	            "Stalwart did not answer %s", call_id);
	return NULL;
}

/*
 * A `/set` that answered without error can still have refused the one
 * object: `notCreated` / `notUpdated` carry the reason per object.
 */
static gboolean
check_set(
	JsonObject   *set,
	const gchar  *bucket,
	const gchar  *id,
	const gchar  *what,
	GError      **error
){
	JsonNode *refusals = json_object_get_member(set, bucket);
	JsonObject *refused;

	if (refusals == NULL || !JSON_NODE_HOLDS_OBJECT(refusals))
		return TRUE;

	refused = json_object_get_member(json_node_get_object(refusals), id) != NULL &&
	          JSON_NODE_HOLDS_OBJECT(json_object_get_member(
	              json_node_get_object(refusals), id))
		? json_object_get_object_member(json_node_get_object(refusals), id)
		: NULL;
	if (refused == NULL)
		return TRUE;

	g_set_error(error, CLAWT_ERROR,
	            g_strcmp0(string_member(refused, "type"), "alreadyExists") == 0
	            ? CLAWT_ERROR_ALREADY_EXISTS : CLAWT_ERROR_FAILED,
	            "Stalwart would not %s: %s%s%s", what,
	            string_member(refused, "type") != NULL
	            ? string_member(refused, "type") : "refused",
	            string_member(refused, "description") != NULL ? " -- " : "",
	            string_member(refused, "description") != NULL
	            ? string_member(refused, "description") : "");
	return FALSE;
}

static void
on_admin_reply(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Admin *admin = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) root = NULL;
	AdminStep next = admin->next;

	(void)source;

	root = clawt_inbox_http_json_finish(result, NULL, &error);
	if (root == NULL) {
		admin_fail(admin, g_steal_pointer(&error));
		return;
	}

	admin->next = NULL;
	next(admin, root);
}

/* `[name, {accountId: ...` -- the caller adds arguments, then end_call(). */
static void
begin_call(
	JsonBuilder *builder,
	Admin       *admin,
	const gchar *name
){
	json_builder_begin_array(builder);
	json_builder_add_string_value(builder, name);
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "accountId");
	json_builder_add_string_value(builder, admin->account);
}

static void
end_call(
	JsonBuilder *builder,
	const gchar *call_id
){
	json_builder_end_object(builder);
	json_builder_add_string_value(builder, call_id);
	json_builder_end_array(builder);
}

/* Sends the calls (an open array in @calls) and continues at @next. */
static void
admin_request(
	Admin       *admin,
	JsonBuilder *calls,
	AdminStep    next
){
	g_autoptr(JsonBuilder) request = json_builder_new();
	g_autoptr(JsonNode) method_calls = NULL;
	g_autoptr(JsonNode) body = NULL;

	json_builder_end_array(calls);
	method_calls = json_builder_get_root(calls);

	json_builder_begin_object(request);
	json_builder_set_member_name(request, "using");
	json_builder_begin_array(request);
	json_builder_add_string_value(request, JMAP_CORE);
	json_builder_add_string_value(request, STALWART_JMAP);
	json_builder_end_array(request);
	json_builder_set_member_name(request, "methodCalls");
	json_builder_add_value(request, g_steal_pointer(&method_calls));
	json_builder_end_object(request);
	body = json_builder_get_root(request);

	admin->next = next;
	clawt_inbox_http_json_async(admin->session, "POST", admin->api,
	                            admin->authorization, body,
	                            g_task_get_cancellable(admin->task),
	                            on_admin_reply, admin);
}

/* The session: the admin's account id for Stalwart's objects, the API. */
static void
on_admin_session(
	Admin    *admin,
	JsonNode *root
){
	JsonObject *session = JSON_NODE_HOLDS_OBJECT(root)
		? json_node_get_object(root) : NULL;
	JsonNode *accounts = session != NULL
		? json_object_get_member(session, "primaryAccounts") : NULL;
	AdminStep first = admin->next;

	if (accounts != NULL && JSON_NODE_HOLDS_OBJECT(accounts))
		admin->account = g_strdup(string_member(json_node_get_object(accounts),
		                                        STALWART_JMAP));
	admin->api = clawt_inbox_jmap_rebase_url(string_member(session, "apiUrl"),
	                                         admin->base);

	if (admin->account == NULL || admin->api == NULL) {
		admin_fail(admin, g_error_new(CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
			"%s did not offer this login Stalwart's administration objects -- "
			"is it an administrator?", admin->base));
		return;
	}

	first(admin, NULL);
}

static void
on_session_reply(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Admin *admin = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) root = NULL;

	(void)source;

	root = clawt_inbox_http_json_finish(result, NULL, &error);
	if (root == NULL) {
		g_prefix_error(&error, "reaching %s: ", admin->base);
		admin_fail(admin, g_steal_pointer(&error));
		return;
	}

	on_admin_session(admin, root);
}

/* Starts an admin task: the session first, then @first. */
static Admin *
admin_new(
	SoupSession         *session,
	const gchar         *base_url,
	const gchar         *authorization,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	Admin *admin = g_new0(Admin, 1);
	gsize length;

	admin->task = g_task_new(NULL, cancellable, callback, user_data);
	admin->session = g_object_ref(session);
	admin->base = g_strdup(base_url);
	length = strlen(admin->base);
	while (length > 0 && admin->base[length - 1] == '/')
		admin->base[--length] = '\0';
	admin->authorization = g_strdup(authorization);
	g_task_set_task_data(admin->task, admin, admin_free);

	return admin;
}

static void
admin_start(
	Admin     *admin,
	AdminStep  first
){
	g_autofree gchar *url = g_strconcat(admin->base, "/jmap/session", NULL);

	/*
	 * The session itself rather than /.well-known/jmap, which Stalwart
	 * answers with a redirect -- and a credentialed request follows none.
	 */
	admin->next = first;
	clawt_inbox_http_json_async(admin->session, "GET", url, admin->authorization,
	                            NULL, g_task_get_cancellable(admin->task),
	                            on_session_reply, admin);
}

/* ── configure ───────────────────────────────────────────────────── */

static void configure_domain(Admin *admin, JsonNode *reply);
static void configure_relay(Admin *admin, JsonNode *reply);

static void
on_relay_written(
	Admin    *admin,
	JsonNode *root
){
	GError *error = NULL;
	JsonObject *route = response_for(root, "r", &error);
	JsonObject *strategy = route != NULL ? response_for(root, "o", &error) : NULL;

	if (strategy == NULL ||
	    !check_set(route, "notCreated", "relay", "make the relay route", &error) ||
	    !check_set(route, "notUpdated", "relay", "change the relay route", &error) ||
	    !check_set(strategy, "notUpdated", "singleton",
	               "route outbound mail through the relay", &error)) {
		admin_fail(admin, error);
		return;
	}

	admin_done(admin);
}

/* Where mail that is not for this server goes: @route, by name. */
static void
add_outbound_strategy(
	JsonBuilder *calls,
	Admin       *admin,
	const gchar *route
){
	g_autofree gchar *quoted = g_strconcat("'", route, "'", NULL);

	begin_call(calls, admin, "x:MtaOutboundStrategy/set");
	json_builder_set_member_name(calls, "update");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "singleton");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "route");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "match");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "0");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "if");
	json_builder_add_string_value(calls, "is_local_domain(rcpt_domain)");
	json_builder_set_member_name(calls, "then");
	json_builder_add_string_value(calls, "'local'");
	json_builder_end_object(calls);
	json_builder_end_object(calls);
	json_builder_set_member_name(calls, "else");
	json_builder_add_string_value(calls, quoted);
	json_builder_end_object(calls);
	json_builder_end_object(calls);
	json_builder_end_object(calls);
	end_call(calls, "o");
}

/* The route, made or brought up to date, and outbound mail sent through it. */
static void
on_routes(
	Admin    *admin,
	JsonNode *root
){
	GError *error = NULL;
	JsonObject *got = response_for(root, "g", &error);
	g_autoptr(JsonBuilder) calls = NULL;
	JsonNode *list_node;
	const gchar *existing = NULL;
	guint i;

	if (got == NULL) {
		admin_fail(admin, error);
		return;
	}

	list_node = json_object_get_member(got, "list");
	if (list_node != NULL && JSON_NODE_HOLDS_ARRAY(list_node)) {
		JsonArray *list = json_node_get_array(list_node);

		for (i = 0; i < json_array_get_length(list); i++) {
			JsonObject *route = json_array_get_object_element(list, i);

			if (g_strcmp0(string_member(route, "name"),
			              CLAWT_MAILSERVER_RELAY_ROUTE) == 0)
				existing = string_member(route, "id");
		}
	}

	calls = json_builder_new();
	json_builder_begin_array(calls);
	begin_call(calls, admin, "x:MtaRoute/set");
	json_builder_set_member_name(calls, existing != NULL ? "update" : "create");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, existing != NULL ? existing : "relay");
	json_builder_begin_object(calls);
	if (existing == NULL) {
		json_builder_set_member_name(calls, "@type");
		json_builder_add_string_value(calls, "Relay");
		json_builder_set_member_name(calls, "name");
		json_builder_add_string_value(calls, CLAWT_MAILSERVER_RELAY_ROUTE);
	}
	json_builder_set_member_name(calls, "description");
	json_builder_add_string_value(calls, "Written by clawtilla from mailserver.relay_*");
	json_builder_set_member_name(calls, "host");
	json_builder_add_string_value(calls, admin->relay_host);
	json_builder_set_member_name(calls, "port");
	json_builder_add_int_value(calls, admin->relay_port > 0 ? admin->relay_port : 587);
	/* 465 is TLS from the first byte; 587 and 25 begin plain and upgrade */
	json_builder_set_member_name(calls, "implicitTls");
	json_builder_add_boolean_value(calls, admin->relay_port == 465);
	json_builder_set_member_name(calls, "authUsername");
	if (admin->relay_username != NULL)
		json_builder_add_string_value(calls, admin->relay_username);
	else
		json_builder_add_null_value(calls);
	json_builder_set_member_name(calls, "authSecret");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "@type");
	if (admin->relay_secret_env != NULL) {
		/* the value stays in the container's environment, never in Stalwart's store */
		json_builder_add_string_value(calls, "EnvironmentVariable");
		json_builder_set_member_name(calls, "variableName");
		json_builder_add_string_value(calls, admin->relay_secret_env);
	} else
		json_builder_add_string_value(calls, "None");
	json_builder_end_object(calls);
	json_builder_end_object(calls);
	json_builder_end_object(calls);
	end_call(calls, "r");

	add_outbound_strategy(calls, admin, CLAWT_MAILSERVER_RELAY_ROUTE);

	admin_request(admin, calls, on_relay_written);
}

static void
on_relay_removed(
	Admin    *admin,
	JsonNode *root
){
	GError *error = NULL;
	JsonObject *route = response_for(root, "r", &error);

	if (route == NULL ||
	    !check_set(route, "notDestroyed", admin->relay_id,
	               "remove the relay route", &error)) {
		admin_fail(admin, error);
		return;
	}

	admin_done(admin);
}

/* Outbound mail no longer names the route, so it can go. */
static void
remove_relay_route(
	Admin    *admin,
	JsonNode *reply
){
	g_autoptr(JsonBuilder) calls = json_builder_new();

	(void)reply;

	json_builder_begin_array(calls);
	begin_call(calls, admin, "x:MtaRoute/set");
	json_builder_set_member_name(calls, "destroy");
	json_builder_begin_array(calls);
	json_builder_add_string_value(calls, admin->relay_id);
	json_builder_end_array(calls);
	end_call(calls, "r");

	admin_request(admin, calls, on_relay_removed);
}

static void
on_direct_written(
	Admin    *admin,
	JsonNode *root
){
	GError *error = NULL;
	JsonObject *strategy = response_for(root, "o", &error);

	if (strategy == NULL ||
	    !check_set(strategy, "notUpdated", "singleton",
	               "send outbound mail directly", &error)) {
		admin_fail(admin, error);
		return;
	}

	remove_relay_route(admin, NULL);
}

/* Whether the outbound strategy sends what is not local to our route. */
static gboolean
strategy_uses_relay(
	JsonObject *got
){
	JsonNode *list_node = json_object_get_member(got, "list");
	JsonNode *route;
	JsonObject *strategy;

	if (list_node == NULL || !JSON_NODE_HOLDS_ARRAY(list_node) ||
	    json_array_get_length(json_node_get_array(list_node)) == 0)
		return FALSE;

	strategy = json_array_get_object_element(json_node_get_array(list_node), 0);
	route = strategy != NULL ? json_object_get_member(strategy, "route") : NULL;

	return route != NULL && JSON_NODE_HOLDS_OBJECT(route) &&
	       g_strcmp0(string_member(json_node_get_object(route), "else"),
	                 "'" CLAWT_MAILSERVER_RELAY_ROUTE "'") == 0;
}

/*
 * No relay is configured.  The route clawtilla wrote when there was one
 * is taken back: mail went on through a relay the configuration no
 * longer named, for as long as its password still worked.  Any other
 * route, and an outbound strategy somebody pointed elsewhere, is the
 * server's own business.
 */
static void
on_leftover_routes(
	Admin    *admin,
	JsonNode *root
){
	GError *error = NULL;
	JsonObject *routes = response_for(root, "g", &error);
	JsonObject *strategy = routes != NULL ? response_for(root, "s", &error)
	                                      : NULL;
	g_autoptr(JsonBuilder) calls = NULL;
	JsonNode *list_node;
	guint i;

	if (strategy == NULL) {
		admin_fail(admin, error);
		return;
	}

	list_node = json_object_get_member(routes, "list");
	if (list_node != NULL && JSON_NODE_HOLDS_ARRAY(list_node)) {
		JsonArray *list = json_node_get_array(list_node);

		for (i = 0; i < json_array_get_length(list); i++) {
			JsonObject *route = json_array_get_object_element(list, i);

			if (admin->relay_id == NULL &&
			    g_strcmp0(string_member(route, "name"),
			              CLAWT_MAILSERVER_RELAY_ROUTE) == 0)
				admin->relay_id = g_strdup(string_member(route, "id"));
		}
	}

	if (admin->relay_id == NULL) {
		admin_done(admin);
		return;
	}

	if (!strategy_uses_relay(strategy)) {
		remove_relay_route(admin, NULL);
		return;
	}

	/* the strategy first: a route it still names is mail that waits */
	calls = json_builder_new();
	json_builder_begin_array(calls);
	add_outbound_strategy(calls, admin, CLAWT_MAILSERVER_DIRECT_ROUTE);
	admin_request(admin, calls, on_direct_written);
}

static void
configure_relay(
	Admin    *admin,
	JsonNode *reply
){
	g_autoptr(JsonBuilder) calls = NULL;
	gboolean wanted = admin->relay_host != NULL && *admin->relay_host != '\0';

	(void)reply;

	calls = json_builder_new();
	json_builder_begin_array(calls);
	begin_call(calls, admin, "x:MtaRoute/get");
	json_builder_set_member_name(calls, "ids");
	json_builder_add_null_value(calls);
	end_call(calls, "g");

	if (!wanted) {
		begin_call(calls, admin, "x:MtaOutboundStrategy/get");
		json_builder_set_member_name(calls, "ids");
		json_builder_begin_array(calls);
		json_builder_add_string_value(calls, "singleton");
		json_builder_end_array(calls);
		end_call(calls, "s");
	}

	admin_request(admin, calls, wanted ? on_routes : on_leftover_routes);
}

static void
on_domain_made(
	Admin    *admin,
	JsonNode *root
){
	GError *error = NULL;
	JsonObject *set = response_for(root, "d", &error);

	if (set == NULL ||
	    !check_set(set, "notCreated", "domain", "make the domain", &error)) {
		admin_fail(admin, error);
		return;
	}

	configure_relay(admin, NULL);
}

/* Whether @root's Domain/get lists @name; its id in @id when it does. */
static gboolean
domain_listed(
	JsonObject   *got,
	const gchar  *name,
	gchar       **id
){
	JsonNode *list_node = json_object_get_member(got, "list");
	JsonArray *list;
	guint i;

	if (list_node == NULL || !JSON_NODE_HOLDS_ARRAY(list_node))
		return FALSE;

	list = json_node_get_array(list_node);
	for (i = 0; i < json_array_get_length(list); i++) {
		JsonObject *domain = json_array_get_object_element(list, i);

		if (string_member(domain, "name") != NULL &&
		    g_ascii_strcasecmp(string_member(domain, "name"), name) == 0) {
			if (id != NULL)
				*id = g_strdup(string_member(domain, "id"));
			return TRUE;
		}
	}

	return FALSE;
}

static void
on_domains(
	Admin    *admin,
	JsonNode *root
){
	GError *error = NULL;
	JsonObject *got = response_for(root, "g", &error);
	g_autoptr(JsonBuilder) calls = NULL;

	if (got == NULL) {
		admin_fail(admin, error);
		return;
	}

	if (domain_listed(got, admin->domain, NULL)) {
		configure_relay(admin, NULL);
		return;
	}

	/* DKIM managed by Stalwart: it makes the keys and rotates them */
	calls = json_builder_new();
	json_builder_begin_array(calls);
	begin_call(calls, admin, "x:Domain/set");
	json_builder_set_member_name(calls, "create");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "domain");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "name");
	json_builder_add_string_value(calls, admin->domain);
	json_builder_end_object(calls);
	json_builder_end_object(calls);
	end_call(calls, "d");

	admin_request(admin, calls, on_domain_made);
}

static void
configure_domain(
	Admin    *admin,
	JsonNode *reply
){
	g_autoptr(JsonBuilder) calls = NULL;
	static const gchar *const properties[] = { "id", "name" };
	guint i;

	(void)reply;

	if (admin->domain == NULL || *admin->domain == '\0') {
		configure_relay(admin, NULL);
		return;
	}

	calls = json_builder_new();
	json_builder_begin_array(calls);
	begin_call(calls, admin, "x:Domain/get");
	json_builder_set_member_name(calls, "ids");
	json_builder_add_null_value(calls);
	json_builder_set_member_name(calls, "properties");
	json_builder_begin_array(calls);
	for (i = 0; i < G_N_ELEMENTS(properties); i++)
		json_builder_add_string_value(calls, properties[i]);
	json_builder_end_array(calls);
	end_call(calls, "g");

	admin_request(admin, calls, on_domains);
}

static void
on_bootstrapped(
	Admin    *admin,
	JsonNode *root
){
	GError *error = NULL;
	JsonObject *set = response_for(root, "b", &error);

	if (set == NULL ||
	    !check_set(set, "notUpdated", "singleton", "finish its first-run setup",
	               &error)) {
		admin_fail(admin, error);
		return;
	}

	/*
	 * The configuration is written; the mail listeners open only at the
	 * next start, so nothing more can be set until the restart.
	 */
	admin->needs_restart = TRUE;
	admin_done(admin);
}

static void
on_bootstrap_state(
	Admin    *admin,
	JsonNode *root
){
	GError *error = NULL;
	JsonObject *got = response_for(root, "b", &error);
	JsonNode *list_node;
	g_autoptr(JsonBuilder) calls = NULL;

	/*
	 * A configured server answers with an empty list ("singleton" not
	 * found); a server that refuses the object entirely is configured
	 * too, by somebody else's hand -- carry on to the domain either way.
	 */
	if (got == NULL) {
		if (error->code != CLAWT_ERROR_PERMISSION_DENIED) {
			admin_fail(admin, error);
			return;
		}
		g_clear_error(&error);
		configure_domain(admin, NULL);
		return;
	}

	list_node = json_object_get_member(got, "list");
	if (list_node == NULL || !JSON_NODE_HOLDS_ARRAY(list_node) ||
	    json_array_get_length(json_node_get_array(list_node)) == 0) {
		configure_domain(admin, NULL);
		return;
	}

	if (admin->domain == NULL || *admin->domain == '\0') {
		admin_fail(admin, g_error_new(CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
			"Stalwart is waiting for its first-run setup, which needs "
			"mailserver.domain"));
		return;
	}

	calls = json_builder_new();
	json_builder_begin_array(calls);
	begin_call(calls, admin, "x:Bootstrap/set");
	json_builder_set_member_name(calls, "update");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "singleton");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "defaultDomain");
	json_builder_add_string_value(calls, admin->domain);
	json_builder_set_member_name(calls, "defaultHostname");
	json_builder_add_string_value(calls, admin->hostname);
	/*
	 * No ACME: a server on loopback cannot answer Let's Encrypt's
	 * challenge, and the daemon reaches it in plain http there anyway.
	 */
	json_builder_set_member_name(calls, "requestTlsCertificate");
	json_builder_add_boolean_value(calls, FALSE);
	json_builder_set_member_name(calls, "generateDkimKeys");
	json_builder_add_boolean_value(calls, TRUE);
	/* its log goes where podman keeps the container's, for broker-style logs */
	json_builder_set_member_name(calls, "tracer");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "@type");
	json_builder_add_string_value(calls, "Stdout");
	json_builder_set_member_name(calls, "level");
	json_builder_add_string_value(calls, "info");
	json_builder_set_member_name(calls, "enable");
	json_builder_add_boolean_value(calls, TRUE);
	json_builder_set_member_name(calls, "ansi");
	json_builder_add_boolean_value(calls, FALSE);
	json_builder_set_member_name(calls, "multiline");
	json_builder_add_boolean_value(calls, FALSE);
	json_builder_set_member_name(calls, "lossy");
	json_builder_add_boolean_value(calls, FALSE);
	json_builder_set_member_name(calls, "events");
	json_builder_begin_object(calls);
	json_builder_end_object(calls);
	json_builder_set_member_name(calls, "eventsPolicy");
	json_builder_add_string_value(calls, "exclude");
	json_builder_end_object(calls);
	json_builder_end_object(calls);
	json_builder_end_object(calls);
	end_call(calls, "b");

	admin_request(admin, calls, on_bootstrapped);
}

static void
configure_begin(
	Admin    *admin,
	JsonNode *reply
){
	g_autoptr(JsonBuilder) calls = json_builder_new();

	(void)reply;

	json_builder_begin_array(calls);
	begin_call(calls, admin, "x:Bootstrap/get");
	json_builder_set_member_name(calls, "ids");
	json_builder_add_null_value(calls);
	end_call(calls, "b");

	admin_request(admin, calls, on_bootstrap_state);
}

void
clawt_mailserver_configure_async(
	SoupSession                *session,
	const gchar                *base_url,
	const gchar                *authorization,
	const ClawtMailServerSetup *setup,
	GCancellable               *cancellable,
	GAsyncReadyCallback         callback,
	gpointer                    user_data
){
	Admin *admin;

	g_return_if_fail(SOUP_IS_SESSION(session));
	g_return_if_fail(base_url != NULL && authorization != NULL && setup != NULL);

	admin = admin_new(session, base_url, authorization, cancellable, callback,
	                  user_data);
	admin->domain = g_strdup(setup->domain);
	admin->hostname = setup->hostname != NULL
		? g_strdup(setup->hostname)
		: setup->domain != NULL ? g_strconcat("mail.", setup->domain, NULL)
		                        : g_strdup("localhost");
	admin->relay_host = g_strdup(setup->relay_host);
	admin->relay_port = setup->relay_port;
	admin->relay_username = g_strdup(setup->relay_username);
	admin->relay_secret_env = g_strdup(setup->relay_secret_env);

	admin_start(admin, configure_begin);
}

gboolean
clawt_mailserver_configure_finish(
	GAsyncResult  *result,
	gboolean      *needs_restart,
	GError       **error
){
	Admin *admin = g_task_get_task_data(G_TASK(result));

	if (needs_restart != NULL)
		*needs_restart = admin != NULL && admin->needs_restart;
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── create_account ──────────────────────────────────────────────── */

static void
on_account_made(
	Admin    *admin,
	JsonNode *root
){
	GError *error = NULL;
	JsonObject *set = response_for(root, "a", &error);

	if (set == NULL ||
	    !check_set(set, "notCreated", "account", "make the account", &error)) {
		admin_fail(admin, error);
		return;
	}

	admin->address = g_strdup_printf("%s@%s", admin->name, admin->domain);
	admin_done(admin);
}

static void
on_account_domain(
	Admin    *admin,
	JsonNode *root
){
	GError *error = NULL;
	JsonObject *got = response_for(root, "g", &error);
	g_autofree gchar *domain_id = NULL;
	g_autoptr(JsonBuilder) calls = NULL;

	if (got == NULL) {
		admin_fail(admin, error);
		return;
	}

	if (!domain_listed(got, admin->domain, &domain_id) || domain_id == NULL) {
		admin_fail(admin, g_error_new(CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
			"Stalwart has no domain %s; set mailserver.domain (a managed "
			"server makes it at its next start) or make it there first",
			admin->domain));
		return;
	}

	calls = json_builder_new();
	json_builder_begin_array(calls);
	begin_call(calls, admin, "x:Account/set");
	json_builder_set_member_name(calls, "create");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "account");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "@type");
	json_builder_add_string_value(calls, "User");
	json_builder_set_member_name(calls, "name");
	json_builder_add_string_value(calls, admin->name);
	json_builder_set_member_name(calls, "domainId");
	json_builder_add_string_value(calls, domain_id);
	json_builder_set_member_name(calls, "description");
	json_builder_add_string_value(calls, "An agent's inbox, made by clawtilla");
	json_builder_set_member_name(calls, "credentials");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "0");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "@type");
	json_builder_add_string_value(calls, "Password");
	json_builder_set_member_name(calls, "secret");
	json_builder_add_string_value(calls, admin->password);
	json_builder_end_object(calls);
	json_builder_end_object(calls);
	json_builder_end_object(calls);
	json_builder_end_object(calls);
	end_call(calls, "a");

	admin_request(admin, calls, on_account_made);
}

static void
account_begin(
	Admin    *admin,
	JsonNode *reply
){
	g_autoptr(JsonBuilder) calls = json_builder_new();

	(void)reply;

	json_builder_begin_array(calls);
	begin_call(calls, admin, "x:Domain/get");
	json_builder_set_member_name(calls, "ids");
	json_builder_add_null_value(calls);
	end_call(calls, "g");

	admin_request(admin, calls, on_account_domain);
}

/* A local part an address can carry, so a name cannot become a header. */
static gboolean
name_is_valid(
	const gchar *name
){
	const gchar *p;

	if (name == NULL || *name == '\0' || strlen(name) > 64)
		return FALSE;
	for (p = name; *p != '\0'; p++) {
		if (!g_ascii_isalnum(*p) && *p != '.' && *p != '-' && *p != '_')
			return FALSE;
	}
	return name[0] != '.' && name[strlen(name) - 1] != '.';
}

void
clawt_mailserver_create_account_async(
	SoupSession         *session,
	const gchar         *base_url,
	const gchar         *authorization,
	const gchar         *name,
	const gchar         *domain,
	const gchar         *password,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	Admin *admin;

	g_return_if_fail(SOUP_IS_SESSION(session));
	g_return_if_fail(base_url != NULL && authorization != NULL);

	admin = admin_new(session, base_url, authorization, cancellable, callback,
	                  user_data);

	if (!name_is_valid(name) || domain == NULL || *domain == '\0' ||
	    password == NULL) {
		admin_fail(admin, g_error_new(CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			"an account needs a name of letters, digits, '.', '-' and '_', "
			"and a domain"));
		return;
	}

	admin->name = g_ascii_strdown(name, -1);
	admin->domain = g_ascii_strdown(domain, -1);
	admin->password = g_strdup(password);

	admin_start(admin, account_begin);
}

gchar *
clawt_mailserver_create_account_finish(
	GAsyncResult  *result,
	GError       **error
){
	Admin *admin = g_task_get_task_data(G_TASK(result));

	if (!g_task_propagate_boolean(G_TASK(result), error))
		return NULL;
	return g_strdup(admin->address);
}

/* ── dns ─────────────────────────────────────────────────────────── */

static void
on_dns_domains(
	Admin    *admin,
	JsonNode *root
){
	GError *error = NULL;
	JsonObject *got = response_for(root, "g", &error);
	JsonNode *list_node;
	guint i;

	if (got == NULL) {
		admin_fail(admin, error);
		return;
	}

	list_node = json_object_get_member(got, "list");
	for (i = 0; list_node != NULL && JSON_NODE_HOLDS_ARRAY(list_node) &&
	            i < json_array_get_length(json_node_get_array(list_node)); i++) {
		JsonObject *domain = json_array_get_object_element(
			json_node_get_array(list_node), i);

		if (g_ascii_strcasecmp(string_member(domain, "name") != NULL
		                       ? string_member(domain, "name") : "",
		                       admin->domain) == 0)
			admin->zone = g_strdup(string_member(domain, "dnsZoneFile"));
	}

	if (admin->zone == NULL) {
		admin_fail(admin, g_error_new(CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
			"Stalwart has no domain %s yet", admin->domain));
		return;
	}

	admin_done(admin);
}

static void
dns_begin(
	Admin    *admin,
	JsonNode *reply
){
	g_autoptr(JsonBuilder) calls = json_builder_new();

	(void)reply;

	json_builder_begin_array(calls);
	begin_call(calls, admin, "x:Domain/get");
	json_builder_set_member_name(calls, "ids");
	json_builder_add_null_value(calls);
	json_builder_set_member_name(calls, "properties");
	json_builder_begin_array(calls);
	json_builder_add_string_value(calls, "name");
	json_builder_add_string_value(calls, "dnsZoneFile");
	json_builder_end_array(calls);
	end_call(calls, "g");

	admin_request(admin, calls, on_dns_domains);
}

void
clawt_mailserver_dns_async(
	SoupSession         *session,
	const gchar         *base_url,
	const gchar         *authorization,
	const gchar         *domain,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	Admin *admin;

	g_return_if_fail(SOUP_IS_SESSION(session));
	g_return_if_fail(base_url != NULL && authorization != NULL);

	admin = admin_new(session, base_url, authorization, cancellable, callback,
	                  user_data);
	if (domain == NULL || *domain == '\0') {
		admin_fail(admin, g_error_new(CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
			"mailserver.domain is not set"));
		return;
	}
	admin->domain = g_strdup(domain);
	admin_start(admin, dns_begin);
}

gchar *
clawt_mailserver_dns_finish(
	GAsyncResult  *result,
	GError       **error
){
	Admin *admin = g_task_get_task_data(G_TASK(result));

	if (!g_task_propagate_boolean(G_TASK(result), error))
		return NULL;
	return g_strdup(admin->zone);
}
