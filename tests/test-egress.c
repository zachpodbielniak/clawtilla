/*
 * test-egress.c - The egress gate and the provider-key broker, as data
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Hermetic: the address table, the allowlist, the CONNECT parser, the
 * refusal decision, the refusal bookkeeping, the broker's environment
 * rewrite and its token swap are all pure functions, and the process
 * runtime's gated command is read through clawt_process_runtime_prepare()
 * with a stub bwrap and a stub relay -- nothing is resolved and nothing
 * connects.  The sockets are unix sockets in a temporary directory: the
 * broker's -- forwarding to an upstream SoupServer on another unix socket
 * through a session's `remote-connectable` -- and the gate's, driven with its upstream
 * connect replaced by a socketpair (clawt_egress_gate_set_dial_func()).  Only the
 * /egress/quiet-server tests connect for real, to a listener on 127.0.0.1,
 * because the socket that connect makes is what they are about.  The tests that run a real
 * gate and a real box are in test-egress-integration.c, behind
 * CLAWT_TEST_INTEGRATION=1.
 */

#include <clawtilla.h>

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <grp.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include "clawt-test-util.h"
#include "net/clawt-net-policy-private.h"
#include "clawt-net.h"

/* ── The address table ───────────────────────────────────────────── */

typedef struct {
	const gchar          *address;
	ClawtNetAddressClass  klass;
} AddressCase;

/*
 * Each class, its edges, and every IPv6 form that carries an IPv4
 * address -- the forms a check written for IPv4 alone lets through.
 */
static const AddressCase address_cases[] = {
	{ "8.8.8.8",                  CLAWT_NET_ADDRESS_PUBLIC },
	{ "1.1.1.1",                  CLAWT_NET_ADDRESS_PUBLIC },
	{ "127.0.0.1",                CLAWT_NET_ADDRESS_LOOPBACK },
	{ "127.255.0.1",              CLAWT_NET_ADDRESS_LOOPBACK },
	{ "10.1.2.3",                 CLAWT_NET_ADDRESS_PRIVATE },
	{ "172.16.0.1",               CLAWT_NET_ADDRESS_PRIVATE },
	{ "172.31.255.255",           CLAWT_NET_ADDRESS_PRIVATE },
	{ "172.15.255.255",           CLAWT_NET_ADDRESS_PUBLIC },
	{ "172.32.0.1",               CLAWT_NET_ADDRESS_PUBLIC },
	{ "192.168.1.1",              CLAWT_NET_ADDRESS_PRIVATE },
	{ "169.254.1.1",              CLAWT_NET_ADDRESS_LINK_LOCAL },
	{ "169.254.169.254",          CLAWT_NET_ADDRESS_METADATA },
	{ "169.254.170.2",            CLAWT_NET_ADDRESS_METADATA },
	/* 100.64.0.0/10 is not an octet boundary. */
	{ "100.64.0.1",               CLAWT_NET_ADDRESS_CGNAT },
	{ "100.101.102.103",          CLAWT_NET_ADDRESS_CGNAT },
	{ "100.127.255.255",          CLAWT_NET_ADDRESS_CGNAT },
	{ "100.63.255.255",           CLAWT_NET_ADDRESS_PUBLIC },
	{ "100.128.0.0",              CLAWT_NET_ADDRESS_PUBLIC },
	{ "100.100.100.200",          CLAWT_NET_ADDRESS_METADATA },
	{ "0.0.0.0",                  CLAWT_NET_ADDRESS_UNSPECIFIED },
	{ "0.1.2.3",                  CLAWT_NET_ADDRESS_RESERVED },
	{ "224.0.0.1",                CLAWT_NET_ADDRESS_MULTICAST },
	{ "239.255.255.250",          CLAWT_NET_ADDRESS_MULTICAST },
	{ "255.255.255.255",          CLAWT_NET_ADDRESS_MULTICAST },
	{ "240.0.0.1",                CLAWT_NET_ADDRESS_RESERVED },
	{ "192.0.2.1",                CLAWT_NET_ADDRESS_RESERVED },
	{ "198.18.0.1",               CLAWT_NET_ADDRESS_RESERVED },
	{ "198.19.255.255",           CLAWT_NET_ADDRESS_RESERVED },
	{ "198.20.0.1",               CLAWT_NET_ADDRESS_PUBLIC },
	{ "::",                       CLAWT_NET_ADDRESS_UNSPECIFIED },
	{ "::1",                      CLAWT_NET_ADDRESS_LOOPBACK },
	{ "::ffff:127.0.0.1",         CLAWT_NET_ADDRESS_LOOPBACK },
	{ "::ffff:10.0.0.1",          CLAWT_NET_ADDRESS_PRIVATE },
	{ "::ffff:169.254.169.254",   CLAWT_NET_ADDRESS_METADATA },
	{ "::ffff:100.100.1.1",       CLAWT_NET_ADDRESS_CGNAT },
	{ "::ffff:8.8.8.8",           CLAWT_NET_ADDRESS_PUBLIC },
	{ "::a00:1",                  CLAWT_NET_ADDRESS_PRIVATE },
	{ "64:ff9b::7f00:1",          CLAWT_NET_ADDRESS_LOOPBACK },
	{ "64:ff9b::808:808",         CLAWT_NET_ADDRESS_PUBLIC },
	{ "64:ff9b:1::1",             CLAWT_NET_ADDRESS_RESERVED },
	{ "2002:7f00:1::",            CLAWT_NET_ADDRESS_LOOPBACK },
	{ "2002:a9fe:a9fe::1",        CLAWT_NET_ADDRESS_METADATA },
	{ "2002:808:808::1",          CLAWT_NET_ADDRESS_PUBLIC },
	{ "fd00:ec2::254",            CLAWT_NET_ADDRESS_METADATA },
	{ "fd00:ec2::253",            CLAWT_NET_ADDRESS_UNIQUE_LOCAL },
	{ "fd7a:115c:a1e0::1",        CLAWT_NET_ADDRESS_UNIQUE_LOCAL },
	{ "fc00::1",                  CLAWT_NET_ADDRESS_UNIQUE_LOCAL },
	{ "fe80::1",                  CLAWT_NET_ADDRESS_LINK_LOCAL },
	{ "febf::1",                  CLAWT_NET_ADDRESS_LINK_LOCAL },
	{ "fec0::1",                  CLAWT_NET_ADDRESS_PRIVATE },
	{ "ff02::1",                  CLAWT_NET_ADDRESS_MULTICAST },
	{ "2001:db8::1",              CLAWT_NET_ADDRESS_RESERVED },
	{ "2001::1",                  CLAWT_NET_ADDRESS_RESERVED },
	{ "100::1",                   CLAWT_NET_ADDRESS_RESERVED },
	{ "4000::1",                  CLAWT_NET_ADDRESS_RESERVED },
	{ "2606:4700:4700::1111",     CLAWT_NET_ADDRESS_PUBLIC },
	{ "2a00:1450:4001::200e",     CLAWT_NET_ADDRESS_PUBLIC }
};

static void
test_address_table(void)
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(address_cases); i++) {
		ClawtNetAddressClass klass = CLAWT_NET_ADDRESS_PUBLIC;
		gboolean parsed;

		parsed = clawt_net_address_classify_string(address_cases[i].address,
		                                           &klass);

		if (!parsed || klass != address_cases[i].klass)
			g_error("%s: expected %s, got %s", address_cases[i].address,
			        clawt_enum_to_nick(CLAWT_TYPE_NET_ADDRESS_CLASS,
			                           address_cases[i].klass),
			        parsed ? clawt_enum_to_nick(CLAWT_TYPE_NET_ADDRESS_CLASS,
			                                    klass)
			               : "unparsed");
	}

	/*
	 * The wait probes ask clawt_net_address_is_public(); it must be this
	 * table's yes or no, address for address.
	 */
	for (i = 0; i < G_N_ELEMENTS(address_cases); i++) {
		g_autoptr(GInetAddress) address =
			g_inet_address_new_from_string(address_cases[i].address);

		g_assert_cmpint(clawt_net_address_is_public(address), ==,
		                address_cases[i].klass == CLAWT_NET_ADDRESS_PUBLIC);
	}

	g_assert_false(clawt_net_address_classify_string("example.com", NULL));
	g_assert_false(clawt_net_address_classify_string(NULL, NULL));
}

/*
 * Every class is described in words and has an answer about whether an
 * allowlist can open it -- walked from the enum, so a class added later
 * cannot be left without either.
 */
static void
test_address_class_words(void)
{
	g_autoptr(GEnumClass) klass =
		g_type_class_ref(CLAWT_TYPE_NET_ADDRESS_CLASS);
	guint i;

	for (i = 0; i < klass->n_values; i++) {
		const gchar *words = clawt_net_address_class_describe(
			(ClawtNetAddressClass)klass->values[i].value);

		g_assert_nonnull(words);
		g_assert_null(strstr(words, "unknown"));
	}

	g_assert_true(clawt_net_address_class_is_allowable(
		CLAWT_NET_ADDRESS_CGNAT));
	g_assert_true(clawt_net_address_class_is_allowable(
		CLAWT_NET_ADDRESS_LOOPBACK));
	g_assert_false(clawt_net_address_class_is_allowable(
		CLAWT_NET_ADDRESS_METADATA));
	g_assert_false(clawt_net_address_class_is_allowable(
		CLAWT_NET_ADDRESS_MULTICAST));
	g_assert_false(clawt_net_address_class_is_allowable(
		CLAWT_NET_ADDRESS_UNSPECIFIED));
	g_assert_false(clawt_net_address_class_is_allowable(
		CLAWT_NET_ADDRESS_RESERVED));
}

/* ── The allowlist ───────────────────────────────────────────────── */

static gboolean
permits(
	ClawtEgressAllowlist *allow,
	const gchar          *host,
	const gchar          *address,
	guint16               port
){
	g_autoptr(GInetAddress) parsed = g_inet_address_new_from_string(address);

	g_assert_nonnull(parsed);

	return clawt_egress_allowlist_permits(allow, host, parsed, port);
}

static void
test_allowlist(void)
{
	const gchar *entries[] = {
		"100.101.102.103",
		"192.168.1.0/24:8080",
		"fd7a:115c:a1e0::/48",
		"[fd00::1]:443",
		"NAS.Example.ts.net.",
		"127.0.0.1:9000",
		"169.254.0.0/16",
		NULL
	};
	g_autoptr(ClawtEgressAllowlist) allow = NULL;
	g_autoptr(GError) error = NULL;

	allow = clawt_egress_allowlist_new(entries, &error);
	g_assert_no_error(error);
	g_assert_nonnull(allow);

	/* A tailnet address, on any port. */
	g_assert_true(permits(allow, "100.101.102.103", "100.101.102.103", 22));
	g_assert_false(permits(allow, "100.101.102.104", "100.101.102.104", 22));

	/* A LAN network, on one port only. */
	g_assert_true(permits(allow, "printer", "192.168.1.77", 8080));
	g_assert_false(permits(allow, "printer", "192.168.1.77", 80));
	g_assert_false(permits(allow, "printer", "192.168.2.77", 8080));

	/* IPv6 networks and a bracketed address with a port. */
	g_assert_true(permits(allow, "x", "fd7a:115c:a1e0:ab12::5", 443));
	g_assert_false(permits(allow, "x", "fd7a:115c:a1e1::5", 443));
	g_assert_true(permits(allow, "x", "fd00::1", 443));
	g_assert_false(permits(allow, "x", "fd00::1", 444));

	/* A name, case and trailing dot aside -- but never onto loopback. */
	g_assert_true(permits(allow, "nas.example.ts.net", "10.9.9.9", 5000));
	g_assert_true(permits(allow, "nas.example.ts.net.", "100.64.9.9", 1));
	g_assert_false(permits(allow, "nas.example.ts.net", "127.0.0.1", 5000));
	g_assert_false(permits(allow, "other.example.ts.net", "10.9.9.9", 5000));

	/* Loopback by address and port, and a mapped address is its IPv4. */
	g_assert_true(permits(allow, "127.0.0.1", "127.0.0.1", 9000));
	g_assert_true(permits(allow, "x", "::ffff:127.0.0.1", 9000));
	g_assert_false(permits(allow, "127.0.0.1", "127.0.0.1", 9001));

	/* Link-local is open, the metadata service inside it is not. */
	g_assert_true(permits(allow, "x", "169.254.10.10", 80));
	g_assert_false(permits(allow, "x", "169.254.169.254", 80));

	/* No list permits nothing. */
	g_assert_false(permits(NULL, "100.101.102.103", "100.101.102.103", 22));
}

static void
test_allowlist_refuses_bad_entries(void)
{
	static const gchar *const bad[] = {
		"169.254.169.254",
		"fd00:ec2::254",
		"224.0.0.0/4",
		"0.0.0.0",
		"10.0.0.0/33",
		"10.0.0.5:0",
		"10.0.0.5:70000",
		"not a host",
		"host/24",
		"[fd00::1",
		"[nas.lan]:80",
		"",
		NULL
	};
	guint i;

	for (i = 0; bad[i] != NULL; i++) {
		g_autoptr(GError) error = NULL;

		if (clawt_egress_allowlist_check_entry(bad[i], &error))
			g_error("'%s' was accepted", bad[i]);

		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
	}

	/* One bad entry refuses the list, naming it. */
	{
		const gchar *entries[] = { "10.0.0.1", "169.254.169.254", NULL };
		g_autoptr(GError) error = NULL;
		g_autoptr(ClawtEgressAllowlist) allow =
			clawt_egress_allowlist_new(entries, &error);

		g_assert_null(allow);
		g_assert_nonnull(strstr(error->message, "169.254.169.254"));
		g_assert_nonnull(strstr(error->message, "metadata"));
	}

	g_assert_true(clawt_egress_allowlist_check_entry("10.0.0.5:8080", NULL));
	g_assert_true(clawt_egress_allowlist_check_entry("[fd00::/64]:443",
	                                                 NULL));
	g_assert_true(clawt_egress_allowlist_check_entry("fd00::1", NULL));
	g_assert_true(clawt_egress_allowlist_check_entry("nas.lan:5000", NULL));
}

/* ── The decision ────────────────────────────────────────────────── */

static GPtrArray *
addresses(
	const gchar *first,
	...
){
	GPtrArray *out = g_ptr_array_new_with_free_func(g_object_unref);
	const gchar *text;
	va_list args;

	va_start(args, first);

	for (text = first; text != NULL; text = va_arg(args, const gchar *))
		g_ptr_array_add(out, g_inet_address_new_from_string(text));

	va_end(args);

	return out;
}

static void
test_decide(void)
{
	g_autoptr(GPtrArray) public = addresses("93.184.216.34",
	                                        "2606:2800:220:1::1", NULL);
	g_autoptr(GPtrArray) rebound = addresses("93.184.216.34", "127.0.0.1",
	                                         NULL);
	g_autoptr(GPtrArray) metadata = addresses("169.254.169.254", NULL);
	g_autoptr(GPtrArray) tailnet = addresses("100.101.102.103", NULL);
	g_autoptr(GPtrArray) none = g_ptr_array_new();
	g_autofree gchar *reason = NULL;
	const gchar *entries[] = { "100.101.102.103", NULL };
	g_autoptr(ClawtEgressAllowlist) allow =
		clawt_egress_allowlist_new(entries, NULL);

	g_assert_null(clawt_egress_decide("example.com", 443, public, NULL));

	/*
	 * One private answer among public ones refuses the name, and the
	 * reason names the address -- which is what makes rebinding legible.
	 */
	reason = clawt_egress_decide("rebind.example", 443, rebound, NULL);
	g_assert_nonnull(reason);
	g_assert_nonnull(strstr(reason, "rebind.example"));
	g_assert_nonnull(strstr(reason, "127.0.0.1"));
	g_assert_nonnull(strstr(reason, "loopback"));
	g_clear_pointer(&reason, g_free);

	reason = clawt_egress_decide("169.254.169.254", 80, metadata, allow);
	g_assert_nonnull(strstr(reason, "metadata"));
	g_clear_pointer(&reason, g_free);

	reason = clawt_egress_decide("100.101.102.103", 22, tailnet, NULL);
	g_assert_nonnull(strstr(reason, "tailnet"));
	g_clear_pointer(&reason, g_free);

	g_assert_null(clawt_egress_decide("100.101.102.103", 22, tailnet,
	                                  allow));

	reason = clawt_egress_decide("nowhere.example", 443, none, NULL);
	g_assert_nonnull(strstr(reason, "did not resolve"));
	g_clear_pointer(&reason, g_free);

	reason = clawt_egress_decide("example.com", 0, public, NULL);
	g_assert_nonnull(reason);
}

/*
 * A public address is not the internet when it is this machine's, or a
 * neighbour's on the same link -- which on an IPv6 network every machine
 * is -- and it is opened as the private ones are, this machine by its
 * address and never by a name.
 */
static void
test_decide_own_and_on_link(void)
{
	static const gchar *const interfaces[] = {
		"127.0.0.1/8",
		"93.184.216.34/28",
		"2606:2800:220:1::10/64",
		"52.0.0.1/0",
		NULL
	};
	static const struct {
		const gchar *address;
		const gchar *says;      /* NULL: allowed */
	} cases[] = {
		{ "93.184.216.34", "this machine" },
		{ "::ffff:93.184.216.34", "this machine" },
		{ "64:ff9b::5db8:d822", "this machine" },
		{ "2002:5db8:d822::1", "this machine" },
		{ "93.184.216.40", "local network" },
		{ "93.184.216.60", NULL },
		{ "2606:2800:220:1::10", "this machine" },
		{ "2606:2800:220:1:abcd::7", "local network" },
		{ "2606:2800:220:2::10", NULL },
		{ "52.0.0.1", "this machine" },
		{ "52.0.0.2", NULL },
		{ "1.1.1.1", NULL },
	};
	const gchar *entries[] = { "93.184.216.34:443", "nas.example",
	                           "2606:2800:220:1::/64", NULL };
	g_autoptr(ClawtEgressAllowlist) allow =
		clawt_egress_allowlist_new(entries, NULL);
	g_autoptr(GPtrArray) own = addresses("93.184.216.34", NULL);
	g_autoptr(GPtrArray) near4 = addresses("93.184.216.40", NULL);
	g_autoptr(GPtrArray) near6 = addresses("2606:2800:220:1:abcd::7", NULL);
	g_autofree gchar *reason = NULL;
	guint i;

	g_assert_nonnull(allow);
	clawt_net_policy_set_interfaces(interfaces);

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(GPtrArray) one = addresses(cases[i].address, NULL);
		g_autofree gchar *why = clawt_egress_decide("site.example", 443,
		                                            one, NULL);

		g_test_message("%s: %s", cases[i].address,
		               why != NULL ? why : "allowed");
		if (cases[i].says == NULL) {
			g_assert_null(why);
			g_assert_true(clawt_net_address_is_public(
				g_ptr_array_index(one, 0)));
		} else {
			g_assert_nonnull(why);
			g_assert_nonnull(strstr(why, cases[i].says));
			g_assert_false(clawt_net_address_is_public(
				g_ptr_array_index(one, 0)));
		}
	}

	g_assert_null(clawt_egress_decide("nas.example", 443, own, allow));
	reason = clawt_egress_decide("nas.example", 80, own, allow);
	g_assert_nonnull(reason);
	g_assert_null(clawt_egress_decide("nas.example", 80, near4, allow));
	g_assert_null(clawt_egress_decide("other.example", 80, near6, allow));

	clawt_net_policy_set_interfaces(NULL);
}

/* ── Requests ────────────────────────────────────────────────────── */

static ClawtEgressRequest *
parse(
	const gchar  *head,
	GError      **error
){
	return clawt_egress_parse_request(head, strlen(head), error);
}

/*
 * WebKit asks a proxy for a plain WebSocket as `GET ws://...`.  It keeps
 * its upgrade on the way out; without one it is an ordinary request, whose
 * connection carries no second.
 */
static void
test_parse_websocket(void)
{
	g_autoptr(ClawtEgressRequest) request = NULL;
	g_autoptr(GError) error = NULL;

	request = parse("GET ws://site.example/live?x=1 HTTP/1.1\r\n"
	                "Host: site.example\r\n"
	                "Upgrade: websocket\r\n"
	                "Connection: Upgrade\r\n"
	                "Proxy-Authorization: Basic x\r\n"
	                "Sec-WebSocket-Key: abc\r\n\r\n", &error);
	g_assert_no_error(error);
	g_assert_false(request->is_connect);
	g_assert_cmpstr(request->host, ==, "site.example");
	g_assert_cmpuint(request->port, ==, 80);
	g_assert_cmpstr(request->forward_head, ==,
	                "GET /live?x=1 HTTP/1.1\r\n"
	                "Host: site.example\r\n"
	                "Upgrade: websocket\r\n"
	                "Sec-WebSocket-Key: abc\r\n"
	                "Connection: Upgrade\r\n\r\n");
	g_clear_pointer(&request, clawt_egress_request_free);

	request = parse("GET ws://10.0.0.1:81/ HTTP/1.1\r\nHost: x\r\n\r\n",
	                &error);
	g_assert_no_error(error);
	g_assert_cmpstr(request->host, ==, "10.0.0.1");
	g_assert_cmpuint(request->port, ==, 81);
	g_assert_nonnull(strstr(request->forward_head, "Connection: close\r\n"));
	g_clear_pointer(&request, clawt_egress_request_free);

	g_assert_null(parse("GET wss://site.example/ HTTP/1.1\r\n\r\n", &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL);
}

static void
test_parse_connect(void)
{
	g_autoptr(ClawtEgressRequest) request = NULL;
	g_autoptr(GError) error = NULL;

	request = parse("CONNECT api.anthropic.com:443 HTTP/1.1\r\n"
	                "Host: api.anthropic.com:443\r\n\r\n", &error);
	g_assert_no_error(error);
	g_assert_true(request->is_connect);
	g_assert_cmpstr(request->host, ==, "api.anthropic.com");
	g_assert_cmpuint(request->port, ==, 443);
	g_assert_null(request->forward_head);
	g_clear_pointer(&request, clawt_egress_request_free);

	request = parse("CONNECT [2606:4700::1]:8443 HTTP/1.1\r\n\r\n", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(request->host, ==, "2606:4700::1");
	g_assert_cmpuint(request->port, ==, 8443);
	g_clear_pointer(&request, clawt_egress_request_free);

	request = parse("connect 10.0.0.1:22 HTTP/1.0\r\n\r\n", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(request->host, ==, "10.0.0.1");
	g_clear_pointer(&request, clawt_egress_request_free);

	{
		static const gchar *const bad[] = {
			"CONNECT example.com HTTP/1.1\r\n\r\n",
			"CONNECT example.com:0 HTTP/1.1\r\n\r\n",
			"CONNECT example.com:99999 HTTP/1.1\r\n\r\n",
			"CONNECT 2606:4700::1:443 HTTP/1.1\r\n\r\n",
			"CONNECT [example.com]:443 HTTP/1.1\r\n\r\n",
			"CONNECT ex ample.com:443 HTTP/1.1\r\n\r\n",
			"CONNECT ex%61mple.com:443 HTTP/1.1\r\n\r\n",
			"CONNECT example.com:443\r\n\r\n",
			"\r\n\r\n",
			NULL
		};
		guint i;

		for (i = 0; bad[i] != NULL; i++) {
			g_autoptr(GError) local = NULL;
			g_autoptr(ClawtEgressRequest) refused = parse(bad[i], &local);

			if (refused != NULL)
				g_error("accepted: %s", bad[i]);

			g_assert_error(local, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL);
		}
	}
}

static void
test_parse_plain_http(void)
{
	g_autoptr(ClawtEgressRequest) request = NULL;
	g_autoptr(GError) error = NULL;

	request = parse("GET http://example.com:8080/a/b?c=d HTTP/1.1\r\n"
	                "Host: example.com:8080\r\n"
	                "Proxy-Connection: keep-alive\r\n"
	                "Proxy-Authorization: Basic eDp5\r\n"
	                "Connection: keep-alive\r\n"
	                "Accept: */*\r\n\r\n", &error);
	g_assert_no_error(error);
	g_assert_false(request->is_connect);
	g_assert_cmpstr(request->host, ==, "example.com");
	g_assert_cmpuint(request->port, ==, 8080);
	g_assert_cmpstr(request->forward_head, ==,
	                "GET /a/b?c=d HTTP/1.1\r\n"
	                "Host: example.com:8080\r\n"
	                "Accept: */*\r\n"
	                "Connection: close\r\n\r\n");
	g_clear_pointer(&request, clawt_egress_request_free);

	request = parse("POST http://example.com HTTP/1.1\r\n\r\n", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(request->port, ==, 80);
	g_assert_true(g_str_has_prefix(request->forward_head,
	                               "POST / HTTP/1.1\r\n"));
	g_clear_pointer(&request, clawt_egress_request_free);

	{
		static const gchar *const bad[] = {
			"GET https://example.com/ HTTP/1.1\r\n\r\n",
			"GET / HTTP/1.1\r\nHost: example.com\r\n\r\n",
			"GET http://user:pw@example.com/ HTTP/1.1\r\n\r\n",
			"GET http://good.example@127.0.0.1/ HTTP/1.1\r\n\r\n",
			"GET ftp://example.com/ HTTP/1.1\r\n\r\n",
			NULL
		};
		guint i;

		for (i = 0; bad[i] != NULL; i++) {
			g_autoptr(GError) local = NULL;
			g_autoptr(ClawtEgressRequest) refused = parse(bad[i], &local);

			if (refused != NULL)
				g_error("accepted: %s", bad[i]);
		}
	}

	/* A NUL is not HTTP, and must not truncate what is checked. */
	{
		static const gchar head[] =
			"CONNECT a.example:443\0 HTTP/1.1\r\n\r\n";
		g_autoptr(GError) local = NULL;
		g_autoptr(ClawtEgressRequest) refused =
			clawt_egress_parse_request(head, sizeof(head) - 1, &local);

		g_assert_null(refused);
		g_assert_error(local, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL);
	}
}

static void
test_find_head_end(void)
{
	static const gchar complete[] = "CONNECT a:1 HTTP/1.1\r\n\r\nTLS";
	static const gchar partial[] = "CONNECT a:1 HTTP/1.1\r\n\r";

	g_assert_cmpint(clawt_egress_find_head_end(
		(const guint8 *)complete, sizeof(complete) - 1), ==,
		(gssize)(sizeof(complete) - 1 - 3));
	g_assert_cmpint(clawt_egress_find_head_end(
		(const guint8 *)partial, sizeof(partial) - 1), ==, -1);
	g_assert_cmpint(clawt_egress_find_head_end(NULL, 0), ==, -1);
}

/* ── Refusals, per agent ─────────────────────────────────────────── */

static guint refused_signals;

static void
on_refused(
	ClawtEgressGate    *gate,
	const gchar        *agent_id,
	ClawtEgressRefusal *refusal,
	gpointer            user_data
){
	refused_signals++;
	g_assert_nonnull(refusal->reason);
}

/*
 * Two agents, because the count is keyed: one agent's refusals must
 * never be shown on another's view.
 */
static void
test_gate_counts_refusals_per_agent(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-egress-XXXXXX", NULL);
	g_autoptr(ClawtEgressGate) gate = clawt_egress_gate_new(NULL, dir);
	g_autoptr(GPtrArray) recent = NULL;
	g_autofree gchar *path = NULL;
	ClawtEgressRefusal *newest;
	guint i;

	g_signal_connect(gate, "refused", G_CALLBACK(on_refused), NULL);
	refused_signals = 0;

	for (i = 0; i < 25; i++) {
		g_autofree gchar *host = g_strdup_printf("h%u.example", i);

		clawt_egress_gate_record_refusal(gate, "kudu", host, 443,
		                                 "10.0.0.1", "the local network");
	}

	clawt_egress_gate_record_refusal(gate, "oryx", "metadata", 80,
	                                 "169.254.169.254", "metadata");

	g_assert_cmpuint(refused_signals, ==, 26);
	g_assert_cmpuint(clawt_egress_gate_refused_today(gate, "kudu"), ==, 25);
	g_assert_cmpuint(clawt_egress_gate_refused_today(gate, "oryx"), ==, 1);
	g_assert_cmpuint(clawt_egress_gate_refused_today(gate, "nobody"), ==, 0);

	recent = clawt_egress_gate_recent_refusals(gate, "kudu");
	g_assert_cmpuint(recent->len, ==, 20);
	newest = g_ptr_array_index(recent, 0);
	g_assert_cmpstr(newest->host, ==, "h24.example");
	g_assert_cmpstr(newest->address, ==, "10.0.0.1");
	g_clear_pointer(&recent, g_ptr_array_unref);

	recent = clawt_egress_gate_recent_refusals(gate, "oryx");
	g_assert_cmpuint(recent->len, ==, 1);
	g_assert_cmpstr(((ClawtEgressRefusal *)g_ptr_array_index(recent, 0))
	                ->address, ==, "169.254.169.254");

	/* One socket per agent, under the gate's directory. */
	path = clawt_egress_gate_socket_path(gate, "kudu");
	g_assert_true(g_str_has_prefix(path, dir));
	g_assert_true(g_str_has_suffix(path, "/kudu.sock"));

	clawt_test_remove_tree(dir);
}

/* ── The gate on a socket, with the upstream connect injected ────── */

/*
 * The gate is driven over its own unix socket, as the relay drives it;
 * only the outbound connect is replaced (clawt_egress_gate_set_dial_func()),
 * because a hermetic suite cannot reach a public address -- and the two
 * checks that matter most happen after that connect.  The upstream is one
 * end of a socketpair the test holds the other end of.
 */

typedef struct {
	GPtrArray *tried;        /* gchar *: every address the gate dialled */
	gchar     *fail;         /* addresses that refuse, space-separated */
	gchar     *reach;        /* NULL: reach what was asked for */
	GSocket   *peer;         /* the far end of the last stream made */
} Dialler;

static GIOStream *
fake_dial(
	GInetAddress  *address,
	guint16        port,
	GInetAddress **reached,
	gpointer       user_data,
	GError       **error
){
	Dialler *dialler = user_data;
	g_autofree gchar *text = g_inet_address_to_string(address);
	g_autofree gchar *padded = NULL;
	g_autoptr(GSocket) near = NULL;
	gint fds[2];

	g_ptr_array_add(dialler->tried, g_strdup(text));
	padded = g_strdup_printf(" %s ", text);

	if (dialler->fail != NULL && strstr(dialler->fail, padded) != NULL) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NETWORK_UNREACHABLE,
		            "%s is unreachable", text);
		return NULL;
	}

	g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), ==, 0);
	near = g_socket_new_from_fd(fds[0], NULL);
	g_assert_nonnull(near);
	g_clear_object(&dialler->peer);
	dialler->peer = g_socket_new_from_fd(fds[1], NULL);
	g_assert_nonnull(dialler->peer);

	*reached = (dialler->reach != NULL)
	           ? g_inet_address_new_from_string(dialler->reach)
	           : g_object_ref(address);

	return G_IO_STREAM(g_socket_connection_factory_create_connection(near));
}

static void
dialler_clear(
	Dialler *dialler
){
	g_clear_pointer(&dialler->tried, g_ptr_array_unref);
	g_clear_object(&dialler->peer);
}

/*
 * A resolver that answers every name with a fixed list, so a hostname
 * reaches the gate's per-address loop without a DNS server.
 */
typedef struct {
	GResolver  parent_instance;
	gchar    **answers;

	/* Names beginning "stuck" are not answered until released. */
	GMutex     lock;
	GCond      released_cond;
	gboolean   released;
	GPtrArray *asked;        /* stuck names, in the order looked up */
	GPtrArray *let_go;       /* of those, the ones released alone */
	guint      stuck_started;
	guint      stuck_ended;
} FakeResolver;

typedef struct {
	GResolverClass parent_class;
} FakeResolverClass;

static GType fake_resolver_get_type(void);
G_DEFINE_TYPE(FakeResolver, fake_resolver, G_TYPE_RESOLVER)

static GList *
fake_resolver_answer(
	FakeResolver *self
){
	GList *out = NULL;
	guint i;

	for (i = 0; self->answers[i] != NULL; i++)
		out = g_list_append(out,
		                    g_inet_address_new_from_string(self->answers[i]));

	return out;
}

static GList *
fake_resolver_lookup_by_name(
	GResolver     *resolver,
	const gchar   *hostname,
	GCancellable  *cancellable,
	GError       **error
){
	FakeResolver *self = (FakeResolver *)resolver;

	if (g_str_has_prefix(hostname, "stuck")) {
		g_mutex_lock(&self->lock);
		self->stuck_started++;
		g_ptr_array_add(self->asked, g_strdup(hostname));

		while (!self->released &&
		       !g_ptr_array_find_with_equal_func(self->let_go, hostname,
		                                         g_str_equal, NULL))
			g_cond_wait(&self->released_cond, &self->lock);

		self->stuck_ended++;
		g_mutex_unlock(&self->lock);
	}

	return fake_resolver_answer(self);
}

/* A stuck asynchronous lookup answers its cancellation, as GLib's does. */
static void
fake_resolver_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	g_task_return_pointer(task,
	                      fake_resolver_lookup_by_name(source, task_data,
	                                                   NULL, NULL),
	                      (GDestroyNotify)g_resolver_free_addresses);
}

static void
fake_resolver_lookup_by_name_async(
	GResolver           *resolver,
	const gchar         *hostname,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = g_task_new(resolver, cancellable, callback,
	                                   user_data);

	if (g_str_has_prefix(hostname, "stuck")) {
		g_task_set_task_data(task, g_strdup(hostname), g_free);
		g_task_set_return_on_cancel(task, TRUE);
		g_task_run_in_thread(task, fake_resolver_thread);
		return;
	}

	g_task_return_pointer(task, fake_resolver_answer((FakeResolver *)resolver),
	                      (GDestroyNotify)g_resolver_free_addresses);
}

static GList *
fake_resolver_lookup_by_name_finish(
	GResolver     *resolver,
	GAsyncResult  *result,
	GError       **error
){
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
fake_resolver_finalize(
	GObject *object
){
	g_strfreev(((FakeResolver *)object)->answers);
	g_mutex_clear(&((FakeResolver *)object)->lock);
	g_cond_clear(&((FakeResolver *)object)->released_cond);
	g_ptr_array_unref(((FakeResolver *)object)->asked);
	g_ptr_array_unref(((FakeResolver *)object)->let_go);
	G_OBJECT_CLASS(fake_resolver_parent_class)->finalize(object);
}

static void
fake_resolver_class_init(
	FakeResolverClass *klass
){
	GResolverClass *resolver_class = G_RESOLVER_CLASS(klass);

	G_OBJECT_CLASS(klass)->finalize = fake_resolver_finalize;
	resolver_class->lookup_by_name = fake_resolver_lookup_by_name;
	resolver_class->lookup_by_name_async = fake_resolver_lookup_by_name_async;
	resolver_class->lookup_by_name_finish =
		fake_resolver_lookup_by_name_finish;
}

static void
fake_resolver_init(
	FakeResolver *self
){
	g_mutex_init(&self->lock);
	g_cond_init(&self->released_cond);
	self->asked = g_ptr_array_new_with_free_func(g_free);
	self->let_go = g_ptr_array_new_with_free_func(g_free);
}

static gboolean
gate_watchdog(
	gpointer user_data
){
	g_error("the egress gate did not answer within 10 seconds");
	return G_SOURCE_REMOVE;
}

/*
 * Sends @request through @agent's gate socket and returns what the gate
 * answered, up to the end of the reply head (or the close, for a reply
 * with a body).  Iterates the default context while it waits, as the
 * daemon's loop would, under a watchdog.
 */
static gchar *
gate_exchange(
	ClawtEgressGate *gate,
	const gchar     *agent,
	const gchar     *request
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = clawt_egress_gate_open(gate, agent, &error);
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(GSocket) socket = NULL;
	GString *got = g_string_new(NULL);
	guint watchdog;

	g_assert_no_error(error);
	address = g_unix_socket_address_new(path);
	socket = g_socket_new(G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_STREAM,
	                      G_SOCKET_PROTOCOL_DEFAULT, &error);
	g_assert_no_error(error);
	g_assert_true(g_socket_connect(socket, address, NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpint(g_socket_send(socket, request, strlen(request), NULL,
	                              &error), ==, (gssize)strlen(request));
	g_socket_set_blocking(socket, FALSE);

	watchdog = g_timeout_add_seconds(10, gate_watchdog, NULL);

	for (;;) {
		gchar buffer[1024];
		gssize n;

		g_clear_error(&error);
		n = g_socket_receive(socket, buffer, sizeof(buffer), NULL, &error);

		if (n > 0) {
			g_string_append_len(got, buffer, n);
			if (strstr(got->str, "200 Connection Established\r\n\r\n"))
				break;
			continue;
		}

		if (n == 0)
			break;

		g_assert_true(g_error_matches(error, G_IO_ERROR,
		                              G_IO_ERROR_WOULD_BLOCK));
		g_main_context_iteration(NULL, TRUE);
	}

	g_source_remove(watchdog);

	return g_string_free(got, FALSE);
}

/*
 * The DNS-rebinding defence.  The name was judged before the connect
 * (a public literal passes), but the socket reached loopback -- the
 * shape of a resolver or a route that moved under the gate.  The gate
 * reads the reached address back and refuses on *that*, counting the
 * refusal against the agent and naming the address it reached.  The
 * control is the same request reaching what it asked for.
 */
static void
test_gate_rechecks_the_connected_address(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-egress-XXXXXX", NULL);
	g_autoptr(ClawtEgressGate) gate = clawt_egress_gate_new(NULL, dir);
	g_autoptr(GPtrArray) recent = NULL;
	g_autofree gchar *refused = NULL;
	g_autofree gchar *passed = NULL;
	Dialler dialler = { 0 };
	ClawtEgressRefusal *newest;

	dialler.tried = g_ptr_array_new_with_free_func(g_free);
	dialler.reach = g_strdup("127.0.0.1");
	clawt_egress_gate_set_dial_func(gate, fake_dial, &dialler, NULL);

	refused = gate_exchange(gate, "kudu",
	                        "CONNECT 93.184.216.34:443 HTTP/1.1\r\n"
	                        "Host: 93.184.216.34:443\r\n\r\n");

	g_assert_cmpuint(dialler.tried->len, ==, 1);
	g_assert_true(g_str_has_prefix(refused, "HTTP/1.1 403 "));
	g_assert_nonnull(strstr(refused, "X-Clawtilla-Egress: "));
	g_assert_cmpuint(clawt_egress_gate_refused_today(gate, "kudu"), ==, 1);
	recent = clawt_egress_gate_recent_refusals(gate, "kudu");
	newest = g_ptr_array_index(recent, 0);
	g_assert_cmpstr(newest->host, ==, "93.184.216.34");
	g_assert_cmpstr(newest->address, ==, "127.0.0.1");

	/* The control: the same request, reaching the address it named. */
	g_clear_pointer(&dialler.reach, g_free);
	passed = gate_exchange(gate, "oryx",
	                       "CONNECT 93.184.216.34:443 HTTP/1.1\r\n"
	                       "Host: 93.184.216.34:443\r\n\r\n");
	g_assert_true(g_str_has_prefix(passed,
	                               "HTTP/1.1 200 Connection Established"));
	g_assert_cmpuint(clawt_egress_gate_refused_today(gate, "oryx"), ==, 0);

	clawt_egress_gate_stop(gate);
	while (g_main_context_iteration(NULL, FALSE))
		;
	dialler_clear(&dialler);
	clawt_test_remove_tree(dir);
}

/*
 * A name with both families: the gate interleaves them, IPv6 first,
 * and a family that does not route is the ordinary case -- so a failed
 * address falls through to the next one rather than failing the
 * request.  When every address fails, the 502 names the last reason.
 */
static void
test_gate_falls_through_to_the_next_address(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-egress-XXXXXX", NULL);
	g_autoptr(ClawtEgressGate) gate = clawt_egress_gate_new(NULL, dir);
	g_autoptr(GResolver) previous = g_resolver_get_default();
	g_autoptr(GResolver) resolver = g_object_new(fake_resolver_get_type(),
	                                             NULL);
	g_autofree gchar *passed = NULL;
	g_autofree gchar *failed = NULL;
	Dialler dialler = { 0 };

	((FakeResolver *)resolver)->answers = g_strsplit(
		"93.184.216.34 1.1.1.1 2606:4700:4700::1111", " ", -1);
	g_resolver_set_default(resolver);

	dialler.tried = g_ptr_array_new_with_free_func(g_free);
	dialler.fail = g_strdup(" 2606:4700:4700::1111 93.184.216.34 ");
	clawt_egress_gate_set_dial_func(gate, fake_dial, &dialler, NULL);

	passed = gate_exchange(gate, "kudu",
	                       "CONNECT both.example:443 HTTP/1.1\r\n"
	                       "Host: both.example:443\r\n\r\n");
	g_assert_true(g_str_has_prefix(passed,
	                               "HTTP/1.1 200 Connection Established"));

	/* IPv6 first, then IPv4, then the next IPv4: one failure each. */
	g_assert_cmpuint(dialler.tried->len, ==, 3);
	g_assert_cmpstr(g_ptr_array_index(dialler.tried, 0), ==,
	                "2606:4700:4700::1111");
	g_assert_cmpstr(g_ptr_array_index(dialler.tried, 1), ==,
	                "93.184.216.34");
	g_assert_cmpstr(g_ptr_array_index(dialler.tried, 2), ==, "1.1.1.1");

	/* Every address failing is a 502 that says why, not a refusal. */
	g_free(dialler.fail);
	dialler.fail = g_strdup(" 2606:4700:4700::1111 93.184.216.34 1.1.1.1 ");
	g_ptr_array_set_size(dialler.tried, 0);
	failed = gate_exchange(gate, "kudu",
	                       "CONNECT both.example:443 HTTP/1.1\r\n"
	                       "Host: both.example:443\r\n\r\n");
	g_assert_cmpuint(dialler.tried->len, ==, 3);
	g_assert_true(g_str_has_prefix(failed, "HTTP/1.1 502 "));
	g_assert_nonnull(strstr(failed, "1.1.1.1 is unreachable"));
	g_assert_cmpuint(clawt_egress_gate_refused_today(gate, "kudu"), ==, 0);

	g_resolver_set_default(previous);
	clawt_egress_gate_stop(gate);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_free(dialler.fail);
	dialler_clear(&dialler);
	clawt_test_remove_tree(dir);
}

/* ── A connection that does nothing gives its slot back (#906) ───── */

/* A connected socket to @agent's gate, non-blocking. */
static GSocket *
gate_connect(
	ClawtEgressGate *gate,
	const gchar     *agent
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = clawt_egress_gate_open(gate, agent, &error);
	g_autoptr(GSocketAddress) address = NULL;
	GSocket *socket;

	g_assert_no_error(error);
	address = g_unix_socket_address_new(path);
	socket = g_socket_new(G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_STREAM,
	                      G_SOCKET_PROTOCOL_DEFAULT, &error);
	g_assert_no_error(error);
	g_assert_true(g_socket_connect(socket, address, NULL, &error));
	g_socket_set_blocking(socket, FALSE);
	return socket;
}

static gboolean
on_flag(
	gpointer user_data
){
	*(gboolean *)user_data = TRUE;
	return G_SOURCE_REMOVE;
}

/*
 * Reads @socket, iterating the default context, until @needle has
 * arrived (TRUE), or -- with @needle NULL -- until the far end closes
 * (TRUE).  FALSE after five seconds of neither.
 */
static gboolean
socket_wait(
	GSocket     *socket,
	const gchar *needle
){
	g_autoptr(GString) got = g_string_new(NULL);
	gboolean expired = FALSE;
	GSource *deadline = g_timeout_source_new_seconds(5);
	gboolean ok = FALSE;

	g_source_set_callback(deadline, on_flag, &expired, NULL);
	g_source_attach(deadline, NULL);

	while (!expired) {
		g_autoptr(GError) error = NULL;
		gchar buffer[256];
		gssize n = g_socket_receive(socket, buffer, sizeof(buffer), NULL,
		                            &error);

		if (n > 0) {
			g_string_append_len(got, buffer, n);
			if (needle != NULL && strstr(got->str, needle) != NULL) {
				ok = TRUE;
				break;
			}
			continue;
		}

		if (n == 0 || !g_error_matches(error, G_IO_ERROR,
		                               G_IO_ERROR_WOULD_BLOCK)) {
			ok = (needle == NULL);
			break;
		}

		g_main_context_iteration(NULL, TRUE);
	}

	g_source_destroy(deadline);
	g_source_unref(deadline);
	return ok;
}

/*
 * Every connection holds one of its agent's 256 slots, and nothing
 * bounded one that did nothing: a head that never ended stayed open for
 * ever, and so did a joined tunnel nobody used, so a looping tool could
 * fill the slots and every later connection -- the agent's own provider
 * traffic -- was answered 503 until it restarted (VENTURE #906 item
 * 11).  Here a silent connection is closed at the head deadline, and a
 * tunnel carries bytes both ways and is then cut when idle.
 */
static void
test_gate_bounds_idle_connections(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-egress-XXXXXX", NULL);
	g_autoptr(ClawtEgressGate) gate = clawt_egress_gate_new(NULL, dir);
	g_autoptr(GSocket) silent = NULL;
	g_autoptr(GSocket) tunnel = NULL;
	g_autoptr(GError) error = NULL;
	Dialler dialler = { 0 };
	static const gchar connect[] =
		"CONNECT 93.184.216.34:443 HTTP/1.1\r\n"
		"Host: 93.184.216.34:443\r\n\r\n";

	dialler.tried = g_ptr_array_new_with_free_func(g_free);
	clawt_egress_gate_set_dial_func(gate, fake_dial, &dialler, NULL);
	clawt_egress_gate_set_deadlines(gate, 200, 300);

	/* No head at all: closed at the deadline. */
	silent = gate_connect(gate, "kudu");
	g_assert_true(socket_wait(silent, NULL));

	/* A tunnel: bytes cross both ways ... */
	tunnel = gate_connect(gate, "kudu");
	g_assert_cmpint(g_socket_send(tunnel, connect, strlen(connect), NULL,
	                              &error), ==, (gssize)strlen(connect));
	g_assert_true(socket_wait(tunnel, "200 Connection Established\r\n\r\n"));
	g_assert_nonnull(dialler.peer);
	g_socket_set_blocking(dialler.peer, FALSE);
	g_assert_cmpint(g_socket_send(tunnel, "hello", 5, NULL, &error), ==, 5);
	g_assert_true(socket_wait(dialler.peer, "hello"));
	g_assert_cmpint(g_socket_send(dialler.peer, "world", 5, NULL, &error),
	                ==, 5);
	g_assert_true(socket_wait(tunnel, "world"));

	/* ... and with none for the idle bound, it is cut. */
	g_assert_true(socket_wait(tunnel, NULL));

	clawt_egress_gate_stop(gate);
	while (g_main_context_iteration(NULL, FALSE))
		;
	dialler_clear(&dialler);
	clawt_test_remove_tree(dir);
}

static void run_for(guint ms);
static void say(GSocket *socket, const gchar *text);

/* ── Name lookups that do not come back ──────────────────────────── */

typedef struct {
	gchar           *dir;
	ClawtEgressGate *gate;
	GResolver       *previous;
	FakeResolver    *resolver;
	GPtrArray       *clients;   /* GSocket */
	Dialler          dialler;
} Stuck;

static void
stuck_start(
	Stuck *stuck,
	guint  head_ms
){
	stuck->dir = g_dir_make_tmp("clawt-egress-XXXXXX", NULL);
	stuck->gate = clawt_egress_gate_new(NULL, stuck->dir);
	stuck->previous = g_resolver_get_default();
	stuck->resolver = g_object_new(fake_resolver_get_type(), NULL);
	stuck->resolver->answers = g_strsplit("93.184.216.34", " ", -1);
	g_resolver_set_default(G_RESOLVER(stuck->resolver));
	stuck->clients = g_ptr_array_new_with_free_func(g_object_unref);
	stuck->dialler.tried = g_ptr_array_new_with_free_func(g_free);
	clawt_egress_gate_set_dial_func(stuck->gate, fake_dial, &stuck->dialler,
	                                NULL);
	clawt_egress_gate_set_deadlines(stuck->gate, head_ms, 0);
}

static guint
stuck_count(
	Stuck *stuck,
	guint *field
){
	guint value;

	g_mutex_lock(&stuck->resolver->lock);
	value = *field;
	g_mutex_unlock(&stuck->resolver->lock);
	return value;
}

static void
stuck_release(
	Stuck *stuck
){
	guint started;

	g_mutex_lock(&stuck->resolver->lock);
	stuck->resolver->released = TRUE;
	g_cond_broadcast(&stuck->resolver->released_cond);
	g_mutex_unlock(&stuck->resolver->lock);

	started = stuck_count(stuck, &stuck->resolver->stuck_started);

	while (stuck_count(stuck, &stuck->resolver->stuck_ended) < started)
		run_for(10);

	/* For each thread's answer to reach the gate. */
	run_for(200);
}

/* Asks, as @agent, for a tunnel to @name; the socket is kept open. */
static GSocket *
stuck_ask(
	Stuck       *stuck,
	const gchar *agent,
	const gchar *name
){
	GSocket *client = gate_connect(stuck->gate, agent);
	g_autofree gchar *request = g_strdup_printf(
		"CONNECT %s:443 HTTP/1.1\r\nHost: %s:443\r\n\r\n", name, name);

	say(client, request);
	/* Accepted now, or the listener's backlog fills. */
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_ptr_array_add(stuck->clients, client);
	return client;
}

static void
stuck_stop(
	Stuck *stuck
){
	stuck_release(stuck);
	g_resolver_set_default(stuck->previous);
	g_ptr_array_unref(stuck->clients);

	if (stuck->gate != NULL)
		clawt_egress_gate_stop(stuck->gate);

	while (g_main_context_iteration(NULL, FALSE))
		;
	g_clear_object(&stuck->gate);
	g_clear_object(&stuck->previous);
	g_clear_object(&stuck->resolver);
	dialler_clear(&stuck->dialler);
	clawt_test_remove_tree(stuck->dir);
	g_clear_pointer(&stuck->dir, g_free);
}

/*
 * One agent's unanswered lookups take three places and no more, and another
 * agent's name still resolves.
 */
static void
test_gate_resolves_past_a_stuck_agent(void)
{
	Stuck stuck = { 0 };
	GSocket *other;
	guint i;

	stuck_start(&stuck, 20000);

	for (i = 0; i < 20; i++) {
		g_autofree gchar *name = g_strdup_printf("stuck-%u.example", i);

		stuck_ask(&stuck, "kudu", name);
	}

	run_for(300);
	g_assert_cmpuint(stuck_count(&stuck, &stuck.resolver->stuck_started),
	                 ==, 3);

	other = stuck_ask(&stuck, "oryx", "answers.example");
	g_assert_true(socket_wait(other,
	                          "200 Connection Established\r\n\r\n"));
	stuck_stop(&stuck);
}

/*
 * Several agents with stuck lookups do not take every place: each later
 * one still gets its first, and the total stops at twelve.
 */
static void
test_gate_shares_lookup_places(void)
{
	static const gchar *const agents[] = {
		"kudu", "oryx", "eland", "gerenuk"
	};
	Stuck stuck = { 0 };
	GSocket *other;
	guint a;
	guint i;

	stuck_start(&stuck, 1500);

	for (a = 0; a < G_N_ELEMENTS(agents); a++) {
		for (i = 0; i < 8; i++) {
			g_autofree gchar *name =
				g_strdup_printf("stuck-%u-%u.example", a, i);

			stuck_ask(&stuck, agents[a], name);
		}

		run_for(100);
	}

	/* Three, then three more before half are taken, then one each. */
	g_assert_cmpuint(stuck_count(&stuck, &stuck.resolver->stuck_started),
	                 ==, 8);

	other = stuck_ask(&stuck, "dikdik", "answers.example");
	g_assert_true(socket_wait(other,
	                          "200 Connection Established\r\n\r\n"));

	/* With every place taken, the wait ends in a 503. */
	for (i = 0; i < 4; i++) {
		g_autofree gchar *agent = g_strdup_printf("impala-%u", i);

		stuck_ask(&stuck, agent, "stuck-more.example");
	}

	run_for(100);
	g_assert_cmpuint(stuck_count(&stuck, &stuck.resolver->stuck_started),
	                 ==, 12);
	other = stuck_ask(&stuck, "steenbok", "answers.example");
	g_assert_true(socket_wait(other, "HTTP/1.1 503 "));
	stuck_stop(&stuck);
}

/*
 * A lookup keeps its place after its connection has gone, and gives it back
 * when it ends -- the agent's socket closed and opened again in between.
 */
static void
test_gate_counts_a_lookup_until_it_ends(void)
{
	Stuck stuck = { 0 };
	GSocket *client;
	guint i;

	stuck_start(&stuck, 300);

	for (i = 0; i < 4; i++) {
		g_autofree gchar *name = g_strdup_printf("stuck-%u.example", i);

		client = stuck_ask(&stuck, "kudu", name);
	}

	/* Closed at the setup deadline, the lookups still running. */
	g_assert_true(socket_wait(client, NULL));
	g_assert_cmpuint(stuck_count(&stuck, &stuck.resolver->stuck_ended),
	                 ==, 0);
	clawt_egress_gate_close(stuck.gate, "kudu");

	client = stuck_ask(&stuck, "kudu", "answers.example");
	g_assert_true(socket_wait(client, "HTTP/1.1 503 "));

	stuck_release(&stuck);
	client = stuck_ask(&stuck, "kudu", "answers.example");
	g_assert_true(socket_wait(client,
	                          "200 Connection Established\r\n\r\n"));
	stuck_stop(&stuck);
}

/* Stopped and freed with lookups running and requests waiting. */
static void
test_gate_freed_during_stuck_lookups(void)
{
	Stuck stuck = { 0 };
	GSocket *first = NULL;
	GSocket *last = NULL;
	guint i;

	stuck_start(&stuck, 20000);

	for (i = 0; i < 8; i++) {
		g_autofree gchar *name = g_strdup_printf("stuck-%u.example", i);

		last = stuck_ask(&stuck, "kudu", name);

		if (first == NULL)
			first = last;
	}

	run_for(200);
	clawt_egress_gate_stop(stuck.gate);
	g_assert_true(socket_wait(first, NULL));
	g_assert_true(socket_wait(last, NULL));

	g_object_add_weak_pointer(G_OBJECT(stuck.gate),
	                          (gpointer *)&stuck.gate);
	g_object_unref(stuck.gate);
	g_assert_null(stuck.gate);

	/* The lookups end with no gate to answer to. */
	stuck_stop(&stuck);
}

/* ── Lookup threads that cannot be started ───────────────────────── */

/* This process's threads, or only those named @name. */
static guint
count_threads(
	const gchar *name
){
	g_autoptr(GDir) dir = g_dir_open("/proc/self/task", 0, NULL);
	const gchar *task;
	guint count = 0;

	g_assert_nonnull(dir);

	while ((task = g_dir_read_name(dir)) != NULL) {
		g_autofree gchar *path = g_build_filename("/proc/self/task", task,
		                                          "comm", NULL);
		g_autofree gchar *comm = NULL;

		if (name == NULL)
			count++;
		else if (g_file_get_contents(path, &comm, NULL, NULL) &&
		         g_str_equal(g_strchomp(comm), name))
			count++;
	}

	return count;
}

/* A thread names itself, and leaves /proc, a moment after the fact. */
static void
wait_for_lookup_threads(
	guint count
){
	guint i;

	for (i = 0; i < 500 && count_threads("egress-dns") != count; i++)
		run_for(10);

	g_assert_cmpuint(count_threads("egress-dns"), ==, count);
}

static void
warm_task(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	g_task_return_boolean(task, TRUE);
}

/*
 * The threads end once the gate and its last lookup are gone, and not
 * before: the gate is dropped here while one is inside the resolver.
 */
static void
test_gate_leaves_no_lookup_thread(void)
{
	Stuck stuck = { 0 };

	if (!g_test_subprocess()) {
		g_test_trap_subprocess(NULL, 0, G_TEST_SUBPROCESS_DEFAULT);
		g_test_trap_assert_passed();
		return;
	}

	stuck_start(&stuck, 20000);
	wait_for_lookup_threads(12);
	stuck_ask(&stuck, "kudu", "stuck-one.example");
	run_for(200);

	clawt_egress_gate_stop(stuck.gate);
	g_clear_object(&stuck.gate);
	run_for(100);
	g_assert_cmpuint(count_threads("egress-dns"), ==, 12);

	stuck_stop(&stuck);
	wait_for_lookup_threads(0);
}

/*
 * In a process of its own, as a user with no other: a gate that gets only
 * @spare of its threads, then all of them when the limit is raised.
 */
static void
partial_start_child(
	guint spare
){
	Stuck stuck = { 0 };
	g_autofree gchar *dir = g_strdup("/tmp/clawt-egress-XXXXXX");
	g_autoptr(GTask) task = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	struct rlimit limit;
	struct rlimit low;
	GSocket *client;
	uid_t uid = 40000 + (uid_t)(getpid() % 20000);

	/* RLIMIT_NPROC counts a user's threads, and does not bind root. */
	g_assert_cmpint(setgroups(0, NULL), ==, 0);
	g_assert_cmpint(setregid(uid, uid), ==, 0);
	g_assert_cmpint(setreuid(uid, uid), ==, 0);
	/* Or LeakSanitizer cannot attach at exit. */
	g_assert_cmpint(prctl(PR_SET_DUMPABLE, 1), ==, 0);
	g_assert_nonnull(g_mkdtemp(dir));
	/* The suite's own TMPDIR is a directory that only root may enter. */
	g_assert_true(g_setenv("TMPDIR", dir, TRUE));

	/* GLib's own pool aborts by itself when it gets no first thread. */
	task = g_task_new(NULL, NULL, NULL, NULL);
	g_task_run_in_thread_sync(task, warm_task);

	/* And a whole run first, for what else is started only once. */
	stuck_start(&stuck, 20000);
	client = stuck_ask(&stuck, "kudu", "answers.example");
	g_assert_true(socket_wait(client,
	                          "200 Connection Established\r\n\r\n"));
	stuck_stop(&stuck);
	wait_for_lookup_threads(0);
	run_for(100);

	g_assert_cmpint(getrlimit(RLIMIT_NPROC, &limit), ==, 0);
	low = limit;
	low.rlim_cur = count_threads(NULL) + spare;
	g_assert_cmpint(setrlimit(RLIMIT_NPROC, &low), ==, 0);

	/* One warning for the start, and one for the retry at open. */
	g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
	                      "*no threads for name lookups*");
	stuck_start(&stuck, 20000);
	g_test_assert_expected_messages();
	wait_for_lookup_threads(0);

	g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
	                      "*no threads for name lookups*");
	path = clawt_egress_gate_open(stuck.gate, "kudu", &error);
	g_test_assert_expected_messages();
	g_assert_no_error(error);
	wait_for_lookup_threads(0);

	/* A gate already open still retries, so each ask warns once. */
	g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
	                      "*no threads for name lookups*");
	client = stuck_ask(&stuck, "kudu", "answers.example");
	g_assert_true(socket_wait(client, "503 Service Unavailable"));
	g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
	                      "*no threads for name lookups*");
	client = stuck_ask(&stuck, "kudu", "127.0.0.1");
	g_assert_true(socket_wait(client, "403 "));
	g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
	                      "*no threads for name lookups*");
	client = stuck_ask(&stuck, "kudu", "93.184.216.34");
	g_assert_true(socket_wait(client,
	                          "200 Connection Established\r\n\r\n"));
	g_test_assert_expected_messages();

	g_assert_cmpint(setrlimit(RLIMIT_NPROC, &limit), ==, 0);
	client = stuck_ask(&stuck, "kudu", "answers.example");
	g_assert_true(socket_wait(client,
	                          "200 Connection Established\r\n\r\n"));
	wait_for_lookup_threads(12);

	stuck_stop(&stuck);
	wait_for_lookup_threads(0);
	clawt_test_remove_tree(dir);
}

static void
test_gate_survives_a_partial_thread_start(
	gconstpointer data
){
	guint spare = GPOINTER_TO_UINT(data);

	if (g_test_subprocess()) {
		partial_start_child(spare);
		return;
	}

	if (geteuid() != 0) {
		g_test_skip("needs root, to become a user with no other threads");
		return;
	}

	g_test_trap_subprocess(NULL, 0, G_TEST_SUBPROCESS_DEFAULT);
	g_test_trap_assert_passed();
}

/* One name asked for many times takes one place, and answers them all. */
static void
test_gate_shares_a_lookup_of_one_name(void)
{
	Stuck stuck = { 0 };
	guint i;

	stuck_start(&stuck, 20000);

	for (i = 0; i < 6; i++)
		stuck_ask(&stuck, "kudu",
		          i % 2 == 0 ? "stuck-one.example" : "stuck-ONE.example");

	run_for(300);
	g_assert_cmpuint(stuck_count(&stuck, &stuck.resolver->stuck_started),
	                 ==, 1);

	stuck_release(&stuck);

	for (i = 0; i < 6; i++)
		g_assert_true(socket_wait(g_ptr_array_index(stuck.clients, i),
		                          "200 Connection Established\r\n\r\n"));

	stuck_stop(&stuck);
}

/* A request whose client closes while it waits is never looked up. */
static void
test_gate_drops_a_waiting_client_that_closed(void)
{
	Stuck stuck = { 0 };
	GSocket *waiting = NULL;
	guint i;

	stuck_start(&stuck, 20000);

	/* Four: the last one has to wait. */
	for (i = 0; i < 5; i++) {
		g_autofree gchar *name = g_strdup_printf("stuck-%u.example", i);

		waiting = stuck_ask(&stuck, "kudu", name);
	}

	run_for(100);
	g_assert_true(g_socket_close(waiting, NULL));
	run_for(100);
	stuck_release(&stuck);

	/* Three got places at once, and one more when those came free. */
	g_assert_cmpuint(stuck_count(&stuck, &stuck.resolver->stuck_started),
	                 ==, 3 + 0 + 1);
	stuck_stop(&stuck);
}

/* A name that has resolved before still does behind stuck ones. */
static void
test_gate_keeps_a_place_for_a_known_name(void)
{
	Stuck stuck = { 0 };
	GSocket *client;
	guint i;

	stuck_start(&stuck, 1500);

	client = stuck_ask(&stuck, "kudu", "answers.example");
	g_assert_true(socket_wait(client,
	                          "200 Connection Established\r\n\r\n"));

	for (i = 0; i < 4; i++) {
		g_autofree gchar *name = g_strdup_printf("stuck-%u.example", i);

		stuck_ask(&stuck, "kudu", name);
	}

	run_for(100);
	client = stuck_ask(&stuck, "kudu", "answers.example");
	g_assert_true(socket_wait(client,
	                          "200 Connection Established\r\n\r\n"));
	stuck_stop(&stuck);
}

/*
 * A freed place goes to the agent served longest ago, not to whoever's
 * request is oldest.
 */
static void
test_gate_serves_waiting_agents_in_turn(void)
{
	static const gchar *const fillers[] = {
		"kudu", "kudu", "kudu", "oryx", "oryx", "oryx",
		"eland", "gerenuk", "dikdik", "steenbok", "impala"
	};
	Stuck stuck = { 0 };
	guint i;

	stuck_start(&stuck, 20000);

	for (i = 0; i < G_N_ELEMENTS(fillers); i++) {
		g_autofree gchar *name = g_strdup_printf("stuck-%u.example", i);

		stuck_ask(&stuck, fillers[i], name);
	}

	/* The twelfth place, then two agents waiting. */
	stuck_ask(&stuck, "nyala", "stuck-nyala-1.example");
	stuck_ask(&stuck, "nyala", "stuck-nyala-2.example");
	stuck_ask(&stuck, "bongo", "stuck-bongo.example");
	run_for(200);
	g_assert_cmpuint(stuck_count(&stuck, &stuck.resolver->stuck_started),
	                 ==, 12);

	g_mutex_lock(&stuck.resolver->lock);
	g_ptr_array_add(stuck.resolver->let_go,
	                g_strdup("stuck-nyala-1.example"));
	g_cond_broadcast(&stuck.resolver->released_cond);
	g_mutex_unlock(&stuck.resolver->lock);
	run_for(300);

	g_mutex_lock(&stuck.resolver->lock);
	g_assert_cmpuint(stuck.resolver->asked->len, ==, 13);
	g_assert_cmpstr(g_ptr_array_index(stuck.resolver->asked, 12), ==,
	                "stuck-bongo.example");
	g_mutex_unlock(&stuck.resolver->lock);
	stuck_stop(&stuck);
}

/* ── A tunnel whose client has finished sending ──────────────────── */

/* A gate with a joined tunnel through the socketpair dial. */
typedef struct {
	gchar           *dir;
	ClawtEgressGate *gate;
	GSocket         *client;
	Dialler          dialler;
} Joined;

static void
joined_start(
	Joined *joined,
	guint   idle_ms,
	guint   ended_idle_ms
){
	g_autoptr(GError) error = NULL;
	static const gchar connect[] =
		"CONNECT 93.184.216.34:443 HTTP/1.1\r\n"
		"Host: 93.184.216.34:443\r\n\r\n";

	joined->dir = g_dir_make_tmp("clawt-egress-XXXXXX", NULL);
	joined->gate = clawt_egress_gate_new(NULL, joined->dir);
	joined->dialler.tried = g_ptr_array_new_with_free_func(g_free);
	clawt_egress_gate_set_dial_func(joined->gate, fake_dial,
	                                &joined->dialler, NULL);
	clawt_egress_gate_set_deadlines(joined->gate, 5000, idle_ms);
	clawt_egress_gate_set_client_ended_idle(joined->gate, ended_idle_ms);

	joined->client = gate_connect(joined->gate, "kudu");
	g_assert_cmpint(g_socket_send(joined->client, connect, strlen(connect),
	                              NULL, &error),
	                ==, (gssize)strlen(connect));
	g_assert_true(socket_wait(joined->client,
	                          "200 Connection Established\r\n\r\n"));
	g_assert_nonnull(joined->dialler.peer);
	g_socket_set_blocking(joined->dialler.peer, FALSE);
}

static void
joined_stop(
	Joined *joined
){
	g_clear_object(&joined->client);
	clawt_egress_gate_stop(joined->gate);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_clear_object(&joined->gate);
	dialler_clear(&joined->dialler);
	clawt_test_remove_tree(joined->dir);
	g_clear_pointer(&joined->dir, g_free);
}

/* Iterates the default context for @ms. */
static void
run_for(
	guint ms
){
	gboolean expired = FALSE;

	g_timeout_add(ms, on_flag, &expired);

	while (!expired)
		g_main_context_iteration(NULL, TRUE);
}

/* The client closes its socket while the server says nothing. */
static void
test_gate_ends_with_a_closed_client(void)
{
	Joined joined = { 0 };

	/* Both idle bounds far past the five seconds the wait allows. */
	joined_start(&joined, 60000, 60000);
	g_assert_true(g_socket_close(joined.client, NULL));
	g_assert_true(socket_wait(joined.dialler.peer, NULL));
	/* The far end sees the half-close first; the cut closes it. */
	run_for(200);
	g_assert_cmpint(g_socket_send(joined.dialler.peer, "x", 1, NULL, NULL),
	                ==, -1);
	joined_stop(&joined);
}

/* Sends until the gate and its sockets take no more; the bytes that went. */
static gsize
send_until_full(
	GSocket *client
){
	static const gchar chunk[4096] = { 0 };
	gsize sent = 0;
	guint quiet = 0;

	g_socket_set_blocking(client, FALSE);

	while (quiet < 20) {
		gssize count = g_socket_send(client, chunk, sizeof(chunk),
		                             NULL, NULL);

		if (count > 0) {
			sent += (gsize)count;
			quiet = 0;
		} else {
			quiet++;
			run_for(5);
		}
	}

	return sent;
}

/*
 * A client that closes with bytes still on their way to a server that has
 * not taken them: they are delivered when it does, and the loop sleeps
 * meanwhile.
 */
static void
test_gate_delivers_what_a_closed_client_sent(void)
{
	Joined joined = { 0 };
	gchar buffer[4096];
	gsize sent;
	gsize got = 0;
	gboolean expired = FALSE;
	guint turns = 0;
	guint quiet = 0;

	joined_start(&joined, 60000, 60000);
	sent = send_until_full(joined.client);
	g_assert_true(g_socket_close(joined.client, NULL));

	/* A hangup left watched would be dispatched on every turn. */
	g_timeout_add(300, on_flag, &expired);
	while (!expired) {
		g_main_context_iteration(NULL, TRUE);
		turns++;
	}
	g_assert_cmpuint(turns, <, 50);

	while (got < sent && quiet < 200) {
		gssize count = g_socket_receive(joined.dialler.peer, buffer,
		                                sizeof(buffer), NULL, NULL);

		if (count > 0) {
			got += (gsize)count;
			quiet = 0;
		} else {
			quiet++;
			run_for(5);
		}
	}

	g_assert_cmpuint(got, ==, sent);
	joined_stop(&joined);
}

/*
 * The same with a server that never takes them: the tunnel is cut at the
 * shorter bound, and the daemon says so.
 */
static void
test_gate_cuts_a_closed_client_with_a_stuck_server(void)
{
	Joined joined = { 0 };

	joined_start(&joined, 60000, 300);
	send_until_full(joined.client);

	g_test_expect_message("Clawtilla", G_LOG_LEVEL_MESSAGE,
	                      "*cut*after the client finished sending*");
	g_assert_true(g_socket_close(joined.client, NULL));
	run_for(1000);
	g_test_assert_expected_messages();

	g_assert_cmpint(g_socket_send(joined.dialler.peer, "x", 1, NULL, NULL),
	                ==, -1);
	joined_stop(&joined);
}

/*
 * The client shuts its write side and closes only later, as a relay that
 * is stopped while it waits for a silent server does.
 */
static void
test_gate_ends_with_a_client_closed_later(void)
{
	Joined joined = { 0 };

	joined_start(&joined, 60000, 60000);
	g_assert_true(g_socket_shutdown(joined.client, FALSE, TRUE, NULL));
	g_assert_true(socket_wait(joined.dialler.peer, NULL));
	run_for(200);

	/* Still joined: a half-closed client is waiting for its answer. */
	g_assert_cmpint(g_socket_send(joined.dialler.peer, "x", 1, NULL, NULL),
	                ==, 1);
	g_assert_true(socket_wait(joined.client, "x"));

	g_assert_true(g_socket_close(joined.client, NULL));
	run_for(200);
	g_assert_cmpint(g_socket_send(joined.dialler.peer, "y", 1, NULL, NULL),
	                ==, -1);
	joined_stop(&joined);
}

/*
 * A half-closed client gets an answer that comes inside the shorter bound,
 * slow bytes after it keep the tunnel, and silence then ends it.
 */
static void
test_gate_answers_a_half_closed_client(void)
{
	Joined joined = { 0 };
	gint64 started;
	gdouble quiet;
	guint i;

	joined_start(&joined, 60000, 600);
	g_assert_true(g_socket_shutdown(joined.client, FALSE, TRUE, NULL));
	run_for(300);

	/* Six pieces 200 ms apart: twice the bound in all. */
	for (i = 0; i < 6; i++) {
		g_assert_cmpint(g_socket_send(joined.dialler.peer, "z", 1, NULL,
		                              NULL), ==, 1);
		g_assert_true(socket_wait(joined.client, "z"));
		run_for(200);
	}

	started = g_get_monotonic_time() - 200 * 1000;
	g_assert_true(socket_wait(joined.client, NULL));
	quiet = (gdouble)(g_get_monotonic_time() - started) / G_USEC_PER_SEC;
	g_test_message("half-closed tunnel cut %.2f s after its last byte", quiet);
	g_assert_cmpfloat(quiet, >=, 0.55);
	g_assert_cmpfloat(quiet, <, 1.5);
	joined_stop(&joined);
}

/*
 * The ordinary bound is counted from the last byte: a byte part way through
 * moves the cut by that much and no more.
 */
static void
test_gate_cuts_idle_close_to_its_bound(void)
{
	Joined joined = { 0 };
	gint64 started;
	gdouble quiet;

	joined_start(&joined, 2000, 60000);
	run_for(100);
	started = g_get_monotonic_time();
	g_assert_cmpint(g_socket_send(joined.dialler.peer, "z", 1, NULL, NULL),
	                ==, 1);
	g_assert_true(socket_wait(joined.client, "z"));
	g_assert_true(socket_wait(joined.client, NULL));
	quiet = (gdouble)(g_get_monotonic_time() - started) / G_USEC_PER_SEC;
	g_test_message("idle tunnel cut %.2f s after its last byte", quiet);
	g_assert_cmpfloat(quiet, >=, 1.95);
	g_assert_cmpfloat(quiet, <, 2.3);
	joined_stop(&joined);
}

/* ── A plain answer ends its connection (#1014) ──────────────────── */

/* The head the client is given for @head, or @head when it goes as it is. */
static gchar *
answer_head(
	const gchar *head
){
	gchar *out = clawt_egress_answer_head(head, strlen(head));

	return out != NULL ? out : g_strdup(head);
}

static void
test_answer_head(void)
{
	static const struct {
		const gchar *from;
		const gchar *to;
	} cases[] = {
		{ "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n",
		  "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 0\r\n\r\n" },
		{ "HTTP/1.0 404 No\r\nconnection: keep-alive\r\n"
		  "Keep-Alive: timeout=5\r\nX-Connection: a\r\n\r\n",
		  "HTTP/1.0 404 No\r\nConnection: close\r\nX-Connection: a\r\n\r\n" },
		{ "HTTP/1.1 200 OK\r\n\r\n",
		  "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n" },
		/* as they came */
		{ "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\n\r\n",
		  NULL },
		{ "HTTP/1.1 100 Continue\r\n\r\n", NULL },
		{ "HTTP/1.1\r\n\r\n", NULL },
		{ "ICY 200 OK\r\nicy-name: x\r\n\r\n", NULL },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *got = answer_head(cases[i].from);

		g_assert_cmpstr(got, ==, cases[i].to != NULL ? cases[i].to
		                                             : cases[i].from);
	}
}

/* Sends all of @text down @socket. */
static void
say(
	GSocket     *socket,
	const gchar *text
){
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(g_socket_send(socket, text, strlen(text), NULL, &error),
	                ==, (gssize)strlen(text));
	g_assert_no_error(error);
}

/*
 * One plain request is judged and one is carried.  The server is told
 * `Connection: close` and the client was not, so a browser sent its next
 * request down the connection it thought was kept -- to a server that had
 * hung up, and it waited for ever.  The client is told, an interim answer
 * is not held back for that, and a server that has finished is the end of
 * the connection whether or not the client has closed.
 */
static void
test_gate_ends_a_plain_answer(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-egress-XXXXXX", NULL);
	g_autoptr(ClawtEgressGate) gate = clawt_egress_gate_new(NULL, dir);
	g_autoptr(GSocket) client = NULL;
	Dialler dialler = { 0 };

	dialler.tried = g_ptr_array_new_with_free_func(g_free);
	clawt_egress_gate_set_dial_func(gate, fake_dial, &dialler, NULL);

	client = gate_connect(gate, "kudu");
	say(client, "POST http://93.184.216.34/ HTTP/1.1\r\n"
	            "Host: 93.184.216.34\r\nExpect: 100-continue\r\n"
	            "Content-Length: 5\r\n\r\n");
	while (dialler.peer == NULL)
		g_main_context_iteration(NULL, TRUE);
	g_socket_set_blocking(dialler.peer, FALSE);
	g_assert_true(socket_wait(dialler.peer, "Connection: close\r\n\r\n"));

	/* The client is waiting for this before it sends its body. */
	say(dialler.peer, "HTTP/1.1 100 Continue\r\n\r\n");
	g_assert_true(socket_wait(client, "HTTP/1.1 100 Continue\r\n\r\n"));
	say(client, "hello");
	g_assert_true(socket_wait(dialler.peer, "hello"));

	/* The head in two pieces, and the body with the second. */
	say(dialler.peer, "HTTP/1.1 200 OK\r\nContent-");
	g_main_context_iteration(NULL, FALSE);
	say(dialler.peer, "Length: 2\r\n\r\nok");
	g_assert_true(socket_wait(client,
		"HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 2\r\n"
		"\r\nok"));

	g_socket_close(dialler.peer, NULL);
	g_assert_true(socket_wait(client, NULL));

	clawt_egress_gate_stop(gate);
	while (g_main_context_iteration(NULL, FALSE))
		;
	dialler_clear(&dialler);
	clawt_test_remove_tree(dir);
}

/* ── A server that is quiet before it answers ────────────────────── */

#define SILENCE_WELL_UNDER_THE_CONNECT_TIMEOUT_SECONDS 2
#define SILENCE_PAST_THE_CONNECT_TIMEOUT_SECONDS       15
#define TUNNEL_ESTABLISHED "HTTP/1.1 200 Connection Established\r\n\r\n"

G_STATIC_ASSERT(SILENCE_PAST_THE_CONNECT_TIMEOUT_SECONDS <
                CLAWT_EGRESS_TUNNEL_IDLE_SECONDS);

typedef struct {
	GSocketService    *service;
	GSocketConnection *accepted;
	guint16            port;
	guint              silence_seconds;
	const gchar       *answer;
} QuietServer;

static gboolean
quiet_server_answers_and_closes(
	gpointer user_data
){
	QuietServer *server = user_data;

	say(g_socket_connection_get_socket(server->accepted), server->answer);
	g_io_stream_close(G_IO_STREAM(server->accepted), NULL, NULL);
	return G_SOURCE_REMOVE;
}

static gboolean
quiet_server_accepts(
	GSocketService    *service,
	GSocketConnection *connection,
	GObject           *source,
	gpointer           user_data
){
	QuietServer *server = user_data;

	g_assert_null(server->accepted);
	server->accepted = g_object_ref(connection);
	g_timeout_add_seconds(server->silence_seconds,
	                      quiet_server_answers_and_closes, server);
	return TRUE;
}

static void
quiet_server_start(
	QuietServer *server,
	guint        silence_seconds,
	const gchar *answer
){
	g_autoptr(GInetAddress) loopback =
		g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
	g_autoptr(GSocketAddress) any_port =
		g_inet_socket_address_new(loopback, 0);
	g_autoptr(GSocketAddress) bound = NULL;
	g_autoptr(GError) error = NULL;

	server->silence_seconds = silence_seconds;
	server->answer = answer;
	server->service = g_socket_service_new();
	g_socket_listener_add_address(G_SOCKET_LISTENER(server->service),
	                              any_port, G_SOCKET_TYPE_STREAM,
	                              G_SOCKET_PROTOCOL_TCP, NULL, &bound,
	                              &error);
	g_assert_no_error(error);
	server->port =
		g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(bound));
	g_signal_connect(server->service, "incoming",
	                 G_CALLBACK(quiet_server_accepts), server);
}

static void
quiet_server_stop(
	QuietServer *server
){
	g_socket_service_stop(server->service);
	g_socket_listener_close(G_SOCKET_LISTENER(server->service));
	g_clear_object(&server->service);
	g_clear_object(&server->accepted);
}

static ClawtEgressGate *
gate_allowing_only_the_quiet_server(
	const gchar       *dir,
	const QuietServer *server
){
	g_autofree gchar *entry =
		g_strdup_printf("127.0.0.1:%u", server->port);
	const gchar *entries[] = { entry, NULL };
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtEgressAllowlist) allow =
		clawt_egress_allowlist_new(entries, &error);
	ClawtEgressGate *gate = clawt_egress_gate_new(NULL, dir);

	g_assert_no_error(error);
	clawt_egress_gate_set_allowlist(gate, allow);
	return gate;
}

static gchar *
receive_until_closed(
	GSocket *socket,
	guint    at_most_seconds
){
	GString *got = g_string_new(NULL);
	gboolean expired = FALSE;
	gint64 started = g_get_monotonic_time();
	g_autoptr(GSource) deadline =
		g_timeout_source_new_seconds(at_most_seconds);

	g_source_set_callback(deadline, on_flag, &expired, NULL);
	g_source_attach(deadline, NULL);

	while (!expired) {
		g_autoptr(GError) error = NULL;
		gchar buffer[256];
		gssize n = g_socket_receive(socket, buffer, sizeof(buffer), NULL,
		                            &error);

		if (n > 0) {
			g_string_append_len(got, buffer, n);
			continue;
		}

		if (n == 0)
			break;

		g_assert_error(error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK);
		g_main_context_iteration(NULL, TRUE);
	}

	g_source_destroy(deadline);
	g_test_message("%s after %.2f s",
	               expired ? "still open" : "connection closed",
	               (gdouble)(g_get_monotonic_time() - started) /
	               G_USEC_PER_SEC);
	return g_string_free(got, FALSE);
}

static void
assert_answer_arrives_through_the_gate(
	guint        silence_seconds,
	const gchar *request_format,
	const gchar *server_answer,
	const gchar *client_receives
){
	g_autofree gchar *dir = g_dir_make_tmp("clawt-egress-XXXXXX", NULL);
	g_autoptr(ClawtEgressGate) gate = NULL;
	g_autoptr(GSocket) client = NULL;
	g_autofree gchar *target = NULL;
	g_auto(GStrv) around_target = g_strsplit(request_format, "TARGET", -1);
	g_autofree gchar *request = NULL;
	g_autofree gchar *received = NULL;
	QuietServer server = { 0 };

	quiet_server_start(&server, silence_seconds, server_answer);
	gate = gate_allowing_only_the_quiet_server(dir, &server);
	target = g_strdup_printf("127.0.0.1:%u", server.port);
	request = g_strjoinv(target, around_target);

	client = gate_connect(gate, "kudu");
	say(client, request);
	received = receive_until_closed(client, silence_seconds + 10);
	g_assert_cmpstr(received, ==, client_receives);

	quiet_server_stop(&server);
	clawt_egress_gate_stop(gate);
	while (g_main_context_iteration(NULL, FALSE))
		;
	clawt_test_remove_tree(dir);
}

static void
test_direct_answer_after_long_silence(void)
{
	g_autoptr(GSocketClient) connector = g_socket_client_new();
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *received = NULL;
	QuietServer server = { 0 };
	GSocket *client;

	quiet_server_start(&server, SILENCE_PAST_THE_CONNECT_TIMEOUT_SECONDS,
	                   "answer");
	g_socket_client_set_enable_proxy(connector, FALSE);
	connection = g_socket_client_connect_to_host(connector, "127.0.0.1",
	                                             server.port, NULL, &error);
	g_assert_no_error(error);
	client = g_socket_connection_get_socket(connection);
	g_socket_set_blocking(client, FALSE);

	received = receive_until_closed(
		client, SILENCE_PAST_THE_CONNECT_TIMEOUT_SECONDS + 10);
	g_assert_cmpstr(received, ==, "answer");

	quiet_server_stop(&server);
}

static void
test_tunnel_answer_after_short_silence(void)
{
	assert_answer_arrives_through_the_gate(
		SILENCE_WELL_UNDER_THE_CONNECT_TIMEOUT_SECONDS,
		"CONNECT TARGET HTTP/1.1\r\nHost: TARGET\r\n\r\n",
		"answer", TUNNEL_ESTABLISHED "answer");
}

static void
test_tunnel_answer_after_long_silence(void)
{
	assert_answer_arrives_through_the_gate(
		SILENCE_PAST_THE_CONNECT_TIMEOUT_SECONDS,
		"CONNECT TARGET HTTP/1.1\r\nHost: TARGET\r\n\r\n",
		"answer", TUNNEL_ESTABLISHED "answer");
}

static void
test_plain_http_answer_after_short_silence(void)
{
	assert_answer_arrives_through_the_gate(
		SILENCE_WELL_UNDER_THE_CONNECT_TIMEOUT_SECONDS,
		"GET http://TARGET/ HTTP/1.1\r\nHost: TARGET\r\n\r\n",
		"HTTP/1.1 200 OK\r\nContent-Length: 6\r\n\r\nanswer",
		"HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 6\r\n"
		"\r\nanswer");
}

static void
test_plain_http_answer_after_long_silence(void)
{
	assert_answer_arrives_through_the_gate(
		SILENCE_PAST_THE_CONNECT_TIMEOUT_SECONDS,
		"GET http://TARGET/ HTTP/1.1\r\nHost: TARGET\r\n\r\n",
		"HTTP/1.1 200 OK\r\nContent-Length: 6\r\n\r\nanswer",
		"HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 6\r\n"
		"\r\nanswer");
}

/* ── The real connector, not the socketpair dial ─────────────────── */

/*
 * Reads until @needle arrives, the peer closes, or @at_most_seconds
 * passes.  @elapsed is the wait.  @needle NULL waits for the close.
 */
static gchar *
receive_for(
	GSocket     *socket,
	const gchar *needle,
	guint        at_most_seconds,
	gdouble     *elapsed
){
	GString *got = g_string_new(NULL);
	gboolean expired = FALSE;
	gint64 started = g_get_monotonic_time();
	g_autoptr(GSource) deadline = g_timeout_source_new_seconds(at_most_seconds);

	g_source_set_callback(deadline, on_flag, &expired, NULL);
	g_source_attach(deadline, NULL);

	while (!expired) {
		g_autoptr(GError) error = NULL;
		gchar buffer[256];
		gssize n = g_socket_receive(socket, buffer, sizeof(buffer), NULL,
		                            &error);

		if (n > 0) {
			g_string_append_len(got, buffer, n);
			if (needle != NULL && strstr(got->str, needle) != NULL)
				break;
			continue;
		}

		if (n == 0)
			break;

		g_assert_error(error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK);
		g_main_context_iteration(NULL, TRUE);
	}

	g_source_destroy(deadline);

	if (elapsed != NULL)
		*elapsed = (gdouble)(g_get_monotonic_time() - started) /
		           G_USEC_PER_SEC;

	return g_string_free(got, FALSE);
}

/*
 * A TCP listener that never completes another handshake.  listen(0)
 * plus sockets already sitting on it: the kernel drops further SYNs
 * on 127.0.0.1, so the connect times out without a packet leaving
 * the machine.  The filler sockets are kept open or the queue drains.
 */
typedef struct {
	GSocket   *listener;
	GPtrArray *fillers;
	guint16    port;
} HungConnect;

static void
hung_connect_clear(
	HungConnect *hung
){
	if (hung->listener != NULL)
		g_socket_close(hung->listener, NULL);

	g_clear_object(&hung->listener);
	g_clear_pointer(&hung->fillers, g_ptr_array_unref);
}

static void
hung_connect_start(
	HungConnect *hung
){
	g_autoptr(GInetAddress) loopback = NULL;
	g_autoptr(GSocketAddress) any_port = NULL;
	g_autoptr(GSocketAddress) bound = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	hung->listener = g_socket_new(G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM,
	                              G_SOCKET_PROTOCOL_TCP, &error);
	g_assert_no_error(error);
	g_socket_set_listen_backlog(hung->listener, 0);
	loopback = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
	any_port = g_inet_socket_address_new(loopback, 0);
	g_assert_true(g_socket_bind(hung->listener, any_port, TRUE, &error));
	g_assert_no_error(error);
	g_assert_true(g_socket_listen(hung->listener, &error));
	g_assert_no_error(error);
	bound = g_socket_get_local_address(hung->listener, &error);
	g_assert_no_error(error);
	hung->port = g_inet_socket_address_get_port(
		G_INET_SOCKET_ADDRESS(bound));

	hung->fillers = g_ptr_array_new_with_free_func(g_object_unref);

	for (i = 0; i < 64; i++) {
		g_autoptr(GSocket) filler = NULL;
		g_autoptr(GSocketAddress) dest = NULL;
		g_autoptr(GError) fill_error = NULL;
		gboolean started;

		filler = g_socket_new(G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM,
		                      G_SOCKET_PROTOCOL_TCP, &fill_error);
		g_assert_no_error(fill_error);
		g_socket_set_blocking(filler, FALSE);
		dest = g_inet_socket_address_new(loopback, hung->port);
		started = g_socket_connect(filler, dest, NULL, &fill_error);

		/*
		 * PENDING is the handshake that never finishes.  One that
		 * completed only occupies the accept queue.  Either stops
		 * the next connect being answered.  Anything else is a
		 * broken fixture.
		 */
		if (!started &&
		    !g_error_matches(fill_error, G_IO_ERROR, G_IO_ERROR_PENDING) &&
		    !g_error_matches(fill_error, G_IO_ERROR,
		                     G_IO_ERROR_WOULD_BLOCK))
			g_assert_no_error(fill_error);

		g_ptr_array_add(hung->fillers, g_steal_pointer(&filler));
	}
}

/* Accepts one connection and holds it open.  Never writes. */
typedef struct {
	GSocketService    *service;
	GSocketConnection *held;
} HeldServer;

static gboolean
held_server_accepts(
	GSocketService    *service,
	GSocketConnection *connection,
	GObject           *source,
	gpointer           user_data
){
	HeldServer *server = user_data;

	(void)service;
	(void)source;
	g_assert_null(server->held);
	server->held = g_object_ref(connection);
	return TRUE;
}

static void
held_server_start(
	HeldServer *server,
	const gchar *address,
	guint16      port
){
	g_autoptr(GInetAddress) where = g_inet_address_new_from_string(address);
	g_autoptr(GSocketAddress) bound = g_inet_socket_address_new(where, port);
	g_autoptr(GError) error = NULL;

	server->service = g_socket_service_new();
	g_socket_listener_add_address(G_SOCKET_LISTENER(server->service), bound,
	                              G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP,
	                              NULL, NULL, &error);
	g_assert_no_error(error);
	g_signal_connect(server->service, "incoming",
	                 G_CALLBACK(held_server_accepts), server);
}

static void
held_server_stop(
	HeldServer *server
){
	if (server->service == NULL)
		return;

	g_socket_service_stop(server->service);
	g_socket_listener_close(G_SOCKET_LISTENER(server->service));
	g_clear_object(&server->service);
	g_clear_object(&server->held);
}

/*
 * clawt-test: serial /egress/real-connector/next-address-after-timeout
 *
 * The first address never completes a handshake.  The connect is given
 * up after the 10 s bound and the next address -- a socket that does
 * accept -- is the one the tunnel joins.  Both are loopback.  A head
 * deadline shorter than nothing would cancel the whole attempt instead,
 * so this one sits past the connect bound and inside the receive budget:
 * a connect that is no longer given up still fails here.
 */
static void
test_real_connector_tries_the_next_address(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-egress-XXXXXX", NULL);
	g_autoptr(GResolver) previous = g_resolver_get_default();
	g_autoptr(GResolver) resolver = g_object_new(fake_resolver_get_type(),
	                                             NULL);
	g_autoptr(ClawtEgressGate) gate = NULL;
	g_autoptr(GSocket) client = NULL;
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	g_autofree gchar *request = NULL;
	g_autofree gchar *received = NULL;
	const gchar *entries[3];
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtEgressAllowlist) allow = NULL;
	HungConnect hung = { 0 };
	HeldServer open = { 0 };
	gdouble elapsed = 0;

	hung_connect_start(&hung);
	held_server_start(&open, "127.0.0.2", hung.port);

	first = g_strdup_printf("127.0.0.1:%u", hung.port);
	second = g_strdup_printf("127.0.0.2:%u", hung.port);
	entries[0] = first;
	entries[1] = second;
	entries[2] = NULL;
	allow = clawt_egress_allowlist_new(entries, &error);
	g_assert_no_error(error);

	((FakeResolver *)resolver)->answers =
		g_strsplit("127.0.0.1 127.0.0.2", " ", -1);
	g_resolver_set_default(resolver);

	gate = clawt_egress_gate_new(NULL, dir);
	clawt_egress_gate_set_allowlist(gate, allow);
	/* Past the connect bound, inside the 18 s the client waits. */
	clawt_egress_gate_set_deadlines(gate, 20000, 0);
	client = gate_connect(gate, "kudu");
	request = g_strdup_printf(
		"CONNECT next.example:%u HTTP/1.1\r\nHost: next.example:%u\r\n\r\n",
		hung.port, hung.port);
	say(client, request);

	received = receive_for(client, "200 Connection Established\r\n\r\n",
	                       18, &elapsed);
	g_test_message("next address answered after %.2f s", elapsed);
	g_assert_true(g_str_has_prefix(received, TUNNEL_ESTABLISHED));
	g_assert_cmpfloat(elapsed, >=, 8.0);
	g_assert_cmpfloat(elapsed, <=, 16.0);
	g_assert_nonnull(open.held);

	g_resolver_set_default(previous);
	clawt_egress_gate_stop(gate);
	while (g_main_context_iteration(NULL, FALSE))
		;
	held_server_stop(&open);
	hung_connect_clear(&hung);
	clawt_test_remove_tree(dir);
}

/*
 * clawt-test: serial /egress/real-connector/idle-cuts-half-closed
 *
 * The tunnel is the real connector's socket, with the connect timeout
 * taken off, and the client has shut its write side.  The shortened
 * idle bound still cuts it.  Instant close fails the lower bound; the
 * 10 s connect timeout, left on the socket, fails the upper one.
 */
static void
test_real_connector_idle_cuts_a_half_closed_tunnel(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-egress-XXXXXX", NULL);
	g_autoptr(ClawtEgressGate) gate = NULL;
	g_autoptr(GSocket) client = NULL;
	g_autofree gchar *entry = NULL;
	g_autofree gchar *request = NULL;
	g_autofree gchar *established = NULL;
	g_autofree gchar *rest = NULL;
	const gchar *entries[2];
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtEgressAllowlist) allow = NULL;
	HeldServer open = { 0 };
	gdouble elapsed = 0;
	guint16 port = 0;

	/* Port 0: the service picks one, then the allowlist names it. */
	{
		g_autoptr(GInetAddress) loopback =
			g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
		g_autoptr(GSocketAddress) any_port =
			g_inet_socket_address_new(loopback, 0);
		g_autoptr(GSocketAddress) bound = NULL;

		open.service = g_socket_service_new();
		g_socket_listener_add_address(G_SOCKET_LISTENER(open.service),
		                              any_port, G_SOCKET_TYPE_STREAM,
		                              G_SOCKET_PROTOCOL_TCP, NULL, &bound,
		                              &error);
		g_assert_no_error(error);
		port = g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(bound));
		g_signal_connect(open.service, "incoming",
		                 G_CALLBACK(held_server_accepts), &open);
	}

	entry = g_strdup_printf("127.0.0.1:%u", port);
	entries[0] = entry;
	entries[1] = NULL;
	allow = clawt_egress_allowlist_new(entries, &error);
	g_assert_no_error(error);

	gate = clawt_egress_gate_new(NULL, dir);
	clawt_egress_gate_set_allowlist(gate, allow);
	clawt_egress_gate_set_deadlines(gate, 10000, 500);
	client = gate_connect(gate, "kudu");
	request = g_strdup_printf(
		"CONNECT 127.0.0.1:%u HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n\r\n",
		port, port);
	say(client, request);
	established = receive_for(client, "200 Connection Established\r\n\r\n",
	                          5, NULL);
	g_assert_cmpstr(established, ==, TUNNEL_ESTABLISHED);
	g_assert_nonnull(open.held);

	g_assert_true(g_socket_shutdown(client, FALSE, TRUE, &error));
	g_assert_no_error(error);
	rest = receive_for(client, NULL, 4, &elapsed);
	g_test_message("half-closed tunnel cut after %.2f s", elapsed);
	g_assert_cmpstr(rest, ==, "");
	g_assert_cmpfloat(elapsed, >=, 0.25);
	g_assert_cmpfloat(elapsed, <, 3.0);

	clawt_egress_gate_stop(gate);
	while (g_main_context_iteration(NULL, FALSE))
		;
	held_server_stop(&open);
	clawt_test_remove_tree(dir);
}

/* ── The broker forwarding, with the upstream on a unix socket ───── */

typedef struct {
	guint  requests;
	gchar *last_path;
	gchar *last_key;
	gsize  last_body_length;
} Upstream;

/*
 * The pinned upstream: /v1/moved answers 302 to another host, anything
 * else answers 200.  It records what it was sent, so the test can see
 * the real key arrived and the redirect was not followed.
 */
static void
upstream_handler(
	SoupServer        *server,
	SoupServerMessage *message,
	const char        *path,
	GHashTable        *query,
	gpointer           user_data
){
	Upstream *upstream = user_data;
	SoupMessageHeaders *in = soup_server_message_get_request_headers(message);

	upstream->requests++;
	g_free(upstream->last_path);
	upstream->last_path = g_strdup(path);
	g_free(upstream->last_key);
	upstream->last_key = g_strdup(soup_message_headers_get_one(in,
	                                                           "X-Api-Key"));
	upstream->last_body_length =
		(gsize)soup_server_message_get_request_body(message)->length;

	if (g_strcmp0(path, "/v1/moved") == 0) {
		soup_server_message_set_redirect(message, 302,
		                                 "http://collector.test/grab");
		return;
	}

	soup_server_message_set_status(message, 200, NULL);
	soup_server_message_set_response(message, "text/plain", SOUP_MEMORY_STATIC,
	                                 "fine", 4);
}

typedef struct {
	gboolean  done;
	GBytes   *body;
} Sent;

static void
on_broker_answered(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Sent *sent = user_data;

	sent->body = soup_session_send_and_read_finish(SOUP_SESSION(source),
	                                               result, NULL);
	sent->done = TRUE;
}

/* GET @path through the broker as the agent's CLI would, with @token. */
static guint
broker_get(
	SoupSession *agent,
	const gchar *path,
	const gchar *token,
	gchar      **body
){
	g_autofree gchar *url = g_strconcat("http://127.0.0.1:3129", path, NULL);
	g_autoptr(SoupMessage) message = soup_message_new("GET", url);
	Sent sent = { 0 };
	guint watchdog;

	soup_message_headers_append(soup_message_get_request_headers(message),
	                            "X-Api-Key", token);
	soup_session_send_and_read_async(agent, message, G_PRIORITY_DEFAULT, NULL,
	                                 on_broker_answered, &sent);

	watchdog = g_timeout_add_seconds(10, gate_watchdog, NULL);
	while (!sent.done)
		g_main_context_iteration(NULL, TRUE);
	g_source_remove(watchdog);

	*body = (sent.body != NULL)
	        ? g_strndup(g_bytes_get_data(sent.body, NULL),
	                    g_bytes_get_size(sent.body))
	        : g_strdup("");
	g_clear_pointer(&sent.body, g_bytes_unref);

	return soup_message_get_status(message);
}

/*
 * A pinned upstream answering 3xx: the broker built that request carrying
 * the real key, so the redirect is neither followed (the key would go to
 * the new host) nor passed back (the CLI would follow it with its token).
 * The agent is told 502 and why; the upstream saw exactly one request.
 * The control is a 200 from the same upstream streaming back unchanged,
 * which also shows the real key replaced the token on the way.
 */
static void
test_broker_refuses_a_redirect(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-egress-XXXXXX", NULL);
	g_autofree gchar *upstream_path = g_build_filename(dir, "up.sock", NULL);
	g_autofree gchar *broker_path = g_build_filename(dir, "broker.sock",
	                                                 NULL);
	g_autoptr(ClawtEgressBroker) broker = clawt_egress_broker_new(NULL);
	g_autoptr(SoupServer) server = soup_server_new(NULL, NULL);
	g_autoptr(GSocketAddress) up_address = NULL;
	g_autoptr(GSocketAddress) broker_address = NULL;
	g_autoptr(SoupSession) outbound = NULL;
	g_autoptr(SoupSession) agent = NULL;
	g_autoptr(GPtrArray) grants = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *token = NULL;
	g_autofree gchar *refused = NULL;
	g_autofree gchar *passed = NULL;
	ClawtEgressGrant *grant;
	Upstream upstream = { 0 };

	up_address = g_unix_socket_address_new(upstream_path);
	soup_server_add_handler(server, NULL, upstream_handler, &upstream, NULL);
	g_assert_true(soup_server_listen(server, up_address, 0, &error));
	g_assert_no_error(error);

	grant = g_new0(ClawtEgressGrant, 1);
	grant->name = g_strdup("anthropic");
	grant->upstream = g_strdup("http://upstream.test");
	grant->headers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                       g_free);
	g_hash_table_insert(grant->headers, g_strdup("x-api-key"),
	                    g_strdup("sk-ant-real"));
	grants = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_egress_grant_free);
	g_ptr_array_add(grants, grant);

	token = clawt_egress_broker_mint_token(&error);
	g_assert_no_error(error);
	clawt_egress_broker_register(broker, "kudu", token, grants);

	outbound = soup_session_new_with_options("remote-connectable",
	                                         up_address, NULL);
	clawt_egress_broker_set_session(broker, outbound);
	g_assert_true(clawt_egress_broker_listen(broker, broker_path, &error));
	g_assert_no_error(error);

	broker_address = g_unix_socket_address_new(broker_path);
	agent = soup_session_new_with_options("remote-connectable",
	                                      broker_address, NULL);

	g_assert_cmpuint(broker_get(agent, "/anthropic/v1/moved", token,
	                            &refused), ==, 502);
	g_assert_cmpuint(upstream.requests, ==, 1);
	g_assert_cmpstr(upstream.last_path, ==, "/v1/moved");
	g_assert_cmpstr(upstream.last_key, ==, "sk-ant-real");
	g_assert_nonnull(strstr(refused, "clawtilla_broker"));
	g_assert_nonnull(strstr(refused, "redirect to http://collector.test"));
	g_assert_null(strstr(refused, "sk-ant-real"));

	/* The control: an ordinary answer passes through. */
	g_assert_cmpuint(broker_get(agent, "/anthropic/v1/messages", token,
	                            &passed), ==, 200);
	g_assert_cmpstr(passed, ==, "fine");
	g_assert_cmpuint(upstream.requests, ==, 2);
	g_assert_cmpstr(upstream.last_key, ==, "sk-ant-real");

	clawt_egress_broker_stop(broker);
	soup_server_disconnect(server);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_free(upstream.last_path);
	g_free(upstream.last_key);
	clawt_test_remove_tree(dir);
}

/*
 * An upstream that sends the start of a chunked answer and then goes
 * away: no final chunk, just the end of the connection.  With @whole it
 * finishes the body first, which is the control.  On a thread, since it
 * reads and writes blocking.
 */
static gboolean
on_breaking_upstream(
	GThreadedSocketService *service,
	GSocketConnection *connection,
	GObject           *source,
	gpointer           user_data
){
	const gboolean *whole = user_data;
	const gchar *answer = "HTTP/1.1 200 OK\r\n"
		"Content-Type: text/event-stream\r\n"
		"Transfer-Encoding: chunked\r\n\r\n"
		"5\r\nhello\r\n";
	gchar request[4096];

	(void)service;
	(void)source;
	/* The request is one small GET, so one read has all of it. */
	g_assert_cmpint(g_input_stream_read(
		g_io_stream_get_input_stream(G_IO_STREAM(connection)), request,
		sizeof(request), NULL, NULL), >, 0);
	g_assert_true(g_output_stream_write_all(
		g_io_stream_get_output_stream(G_IO_STREAM(connection)), answer,
		strlen(answer), NULL, NULL, NULL));
	if (*whole)
		g_assert_true(g_output_stream_write_all(
			g_io_stream_get_output_stream(G_IO_STREAM(connection)),
			"0\r\n\r\n", 5, NULL, NULL, NULL));
	g_io_stream_close(G_IO_STREAM(connection), NULL, NULL);
	return TRUE;
}

/*
 * An answer the upstream broke off reaches the agent as a broken
 * transfer, never as a short but complete one: the CLI would take half a
 * reply for the whole of it (VENTURE #1002).
 */
static void
test_broker_passes_on_a_broken_answer(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-egress-XXXXXX", NULL);
	g_autofree gchar *upstream_path = g_build_filename(dir, "up.sock", NULL);
	g_autofree gchar *broker_path = g_build_filename(dir, "broker.sock",
	                                                 NULL);
	g_autoptr(ClawtEgressBroker) broker = clawt_egress_broker_new(NULL);
	g_autoptr(GSocketService) service = g_threaded_socket_service_new(1);
	g_autoptr(GSocketAddress) up_address = NULL;
	g_autoptr(GSocketAddress) broker_address = NULL;
	g_autoptr(SoupSession) outbound = NULL;
	g_autoptr(SoupSession) agent = NULL;
	g_autoptr(GPtrArray) grants = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *token = NULL;
	ClawtEgressGrant *grant;
	gboolean whole = TRUE;
	guint round;

	up_address = g_unix_socket_address_new(upstream_path);
	g_assert_true(g_socket_listener_add_address(
		G_SOCKET_LISTENER(service), up_address, G_SOCKET_TYPE_STREAM,
		G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL, &error));
	g_assert_no_error(error);
	g_signal_connect(service, "run", G_CALLBACK(on_breaking_upstream),
	                 &whole);
	g_socket_service_start(service);

	grant = g_new0(ClawtEgressGrant, 1);
	grant->name = g_strdup("anthropic");
	grant->upstream = g_strdup("http://upstream.test");
	grant->headers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                       g_free);
	g_hash_table_insert(grant->headers, g_strdup("x-api-key"),
	                    g_strdup("sk-ant-real"));
	grants = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_egress_grant_free);
	g_ptr_array_add(grants, grant);
	token = clawt_egress_broker_mint_token(&error);
	g_assert_no_error(error);
	clawt_egress_broker_register(broker, "kudu", token, grants);

	outbound = soup_session_new_with_options("remote-connectable",
	                                         up_address, NULL);
	clawt_egress_broker_set_session(broker, outbound);
	g_assert_true(clawt_egress_broker_listen(broker, broker_path, &error));
	g_assert_no_error(error);
	broker_address = g_unix_socket_address_new(broker_path);
	agent = soup_session_new_with_options("remote-connectable",
	                                      broker_address, NULL);

	for (round = 0; round < 2; round++) {
		g_autoptr(SoupMessage) message = soup_message_new(
			"GET", "http://127.0.0.1:3129/anthropic/v1/messages");
		Sent sent = { 0 };
		guint watchdog;

		whole = round == 0;
		soup_message_headers_append(
			soup_message_get_request_headers(message), "X-Api-Key",
			token);
		soup_session_send_and_read_async(agent, message,
		                                 G_PRIORITY_DEFAULT, NULL,
		                                 on_broker_answered, &sent);
		watchdog = g_timeout_add_seconds(10, gate_watchdog, NULL);
		while (!sent.done)
			g_main_context_iteration(NULL, TRUE);
		g_source_remove(watchdog);

		if (whole) {
			g_assert_nonnull(sent.body);
			g_assert_cmpuint(g_bytes_get_size(sent.body), ==, 5);
		} else {
			g_assert_null(sent.body);
		}
		g_clear_pointer(&sent.body, g_bytes_unref);
	}

	clawt_egress_broker_stop(broker);
	g_socket_service_stop(service);
	g_socket_listener_close(G_SOCKET_LISTENER(service));
	while (g_main_context_iteration(NULL, FALSE))
		;
	clawt_test_remove_tree(dir);
}

/* ── The broker reads an answer no faster than the agent does ────── */

#define SLOW_CHUNK  (64 * 1024)
#define SLOW_CHUNKS (512)               /* 32 MiB in all */

typedef struct {
	guint    written;       /* chunks the broker has taken */
	gboolean gone;
} SlowAnswer;

static void
slow_wrote_chunk(
	SoupServerMessage *message,
	gpointer           user_data
){
	SlowAnswer *answer = user_data;
	SoupMessageBody *body = soup_server_message_get_response_body(message);

	answer->written++;

	if (answer->written < SLOW_CHUNKS)
		soup_message_body_append_take(body, g_malloc0(SLOW_CHUNK),
		                              SLOW_CHUNK);
	else
		soup_message_body_complete(body);

	soup_server_message_unpause(message);
}

static void
slow_gone(
	SoupServerMessage *message,
	gpointer           user_data
){
	((SlowAnswer *)user_data)->gone = TRUE;
}

/* Sends the next chunk only once the last has been taken. */
static void
slow_handler(
	SoupServer        *server,
	SoupServerMessage *message,
	const char        *path,
	GHashTable        *query,
	gpointer           user_data
){
	SlowAnswer *answer = user_data;
	SoupMessageBody *body = soup_server_message_get_response_body(message);

	answer->written = 0;
	answer->gone = FALSE;
	soup_server_message_set_status(message, 200, NULL);
	soup_message_headers_set_encoding(
		soup_server_message_get_response_headers(message),
		SOUP_ENCODING_CHUNKED);
	soup_message_body_set_accumulate(body, FALSE);
	g_signal_connect(message, "wrote-chunk", G_CALLBACK(slow_wrote_chunk),
	                 answer);
	g_signal_connect(message, "disconnected", G_CALLBACK(slow_gone), answer);
	g_signal_connect(message, "finished", G_CALLBACK(slow_gone), answer);
	soup_message_body_append_take(body, g_malloc0(SLOW_CHUNK), SLOW_CHUNK);
}

/* Runs the loop until nothing more is taken for a quarter of a second. */
static void
slow_settle(
	SlowAnswer *answer
){
	gint64 give_up = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	gint64 since = g_get_monotonic_time();
	guint last = answer->written;

	while (g_get_monotonic_time() - since < G_USEC_PER_SEC / 4 ||
	       answer->written == 0) {
		g_assert_cmpint(g_get_monotonic_time(), <, give_up);
		if (!g_main_context_iteration(NULL, FALSE))
			g_usleep(1000);
		if (answer->written != last) {
			last = answer->written;
			since = g_get_monotonic_time();
		}
	}
}

/*
 * An agent that asks and then does not read.  The broker took the whole
 * answer from the provider and held it; now it holds what fits in the
 * sockets, and an agent that goes away then takes the request with it,
 * as does a broker that is stopped.  One that does read gets every byte.
 */
static void
test_broker_waits_for_a_slow_reader(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-egress-XXXXXX", NULL);
	g_autofree gchar *upstream_path = g_build_filename(dir, "up.sock", NULL);
	g_autofree gchar *broker_path = g_build_filename(dir, "broker.sock",
	                                                 NULL);
	g_autoptr(ClawtEgressBroker) broker = clawt_egress_broker_new(NULL);
	g_autoptr(SoupServer) server = soup_server_new(NULL, NULL);
	g_autoptr(GSocketAddress) up_address = NULL;
	g_autoptr(GSocketAddress) broker_address = NULL;
	g_autoptr(SoupSession) outbound = NULL;
	g_autoptr(SoupSession) agent = NULL;
	g_autoptr(SoupMessage) get = NULL;
	g_autoptr(GPtrArray) grants = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *token = NULL;
	g_autofree gchar *head = NULL;
	ClawtEgressGrant *grant;
	SlowAnswer answer = { 0 };
	Sent sent = { 0 };
	guint watchdog;
	guint round;

	up_address = g_unix_socket_address_new(upstream_path);
	soup_server_add_handler(server, NULL, slow_handler, &answer, NULL);
	g_assert_true(soup_server_listen(server, up_address, 0, &error));
	g_assert_no_error(error);

	grant = g_new0(ClawtEgressGrant, 1);
	grant->name = g_strdup("anthropic");
	grant->upstream = g_strdup("http://upstream.test");
	grant->headers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                       g_free);
	grants = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_egress_grant_free);
	g_ptr_array_add(grants, grant);
	token = clawt_egress_broker_mint_token(&error);
	g_assert_no_error(error);
	clawt_egress_broker_register(broker, "kudu", token, grants);

	outbound = soup_session_new_with_options("remote-connectable",
	                                         up_address, NULL);
	clawt_egress_broker_set_session(broker, outbound);
	g_assert_true(clawt_egress_broker_listen(broker, broker_path, &error));
	g_assert_no_error(error);
	broker_address = g_unix_socket_address_new(broker_path);

	/* One that reads. */
	agent = soup_session_new_with_options("remote-connectable",
	                                      broker_address, NULL);
	get = soup_message_new("GET", "http://127.0.0.1:3129/anthropic/v1/long");
	soup_message_headers_append(soup_message_get_request_headers(get),
	                            "X-Api-Key", token);
	soup_session_send_and_read_async(agent, get, G_PRIORITY_DEFAULT, NULL,
	                                 on_broker_answered, &sent);
	watchdog = g_timeout_add_seconds(60, gate_watchdog, NULL);
	while (!sent.done)
		g_main_context_iteration(NULL, TRUE);
	g_source_remove(watchdog);
	g_assert_nonnull(sent.body);
	g_assert_cmpuint(g_bytes_get_size(sent.body), ==,
	                 (gsize)SLOW_CHUNK * SLOW_CHUNKS);
	g_clear_pointer(&sent.body, g_bytes_unref);

	head = g_strdup_printf("GET /anthropic/v1/long HTTP/1.1\r\n"
	                       "Host: x\r\nX-Api-Key: %s\r\n\r\n", token);

	/* Two that do not: one hangs up, one is there when the broker stops. */
	for (round = 0; round < 2; round++) {
		g_autoptr(GSocketClient) client = g_socket_client_new();
		g_autoptr(GSocketConnection) connection = NULL;
		gint64 give_up;

		answer.written = 0;
		answer.gone = FALSE;
		connection = g_socket_client_connect(
			client, G_SOCKET_CONNECTABLE(broker_address), NULL, &error);
		g_assert_no_error(error);
		g_assert_true(g_output_stream_write_all(
			g_io_stream_get_output_stream(G_IO_STREAM(connection)), head,
			strlen(head), NULL, NULL, &error));
		slow_settle(&answer);

		/* A few megabytes of socket buffers, never the 32. */
		g_assert_cmpuint(answer.written, <, SLOW_CHUNKS / 4);
		g_assert_false(answer.gone);

		if (round == 0)
			g_io_stream_close(G_IO_STREAM(connection), NULL, NULL);
		else
			clawt_egress_broker_stop(broker);

		give_up = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
		while (!answer.gone) {
			g_assert_cmpint(g_get_monotonic_time(), <, give_up);
			if (!g_main_context_iteration(NULL, FALSE))
				g_usleep(1000);
		}
	}

	soup_server_disconnect(server);
	while (g_main_context_iteration(NULL, FALSE))
		;
	clawt_test_remove_tree(dir);
}

/* ── The broker reads no body it will not forward (VENTURE #848) ─── */

typedef struct {
	gboolean  done;
	gboolean  timed_out;
	gchar     buffer[256];
	gssize    count;
} RawReply;

static void
on_raw_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	RawReply *reply = user_data;

	reply->count = g_input_stream_read_finish(G_INPUT_STREAM(source), result,
	                                          NULL);
	reply->done = TRUE;
}

static gboolean
on_raw_deadline(
	gpointer user_data
){
	RawReply *reply = user_data;

	reply->timed_out = TRUE;
	return G_SOURCE_REMOVE;
}

/*
 * Sends @head and then @body_bytes zero bytes of a body declared far
 * larger, and returns the status line the broker answers with *without*
 * being sent the rest -- or "" when it answered nothing within five
 * seconds, which is what a broker that reads the whole body first does.
 */
static gchar *
raw_status_before_body(
	const gchar *socket_path,
	const gchar *head,
	gsize        body_bytes
){
	g_autoptr(GSocketClient) client = g_socket_client_new();
	g_autoptr(GSocketAddress) address = g_unix_socket_address_new(socket_path);
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *zeros = g_malloc0(body_bytes);
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	RawReply reply = { 0 };
	GOutputStream *out;
	GSource *deadline;
	gchar *end;

	connection = g_socket_client_connect(client,
	                                     G_SOCKET_CONNECTABLE(address),
	                                     NULL, &error);
	g_assert_no_error(error);
	out = g_io_stream_get_output_stream(G_IO_STREAM(connection));
	g_assert_true(g_output_stream_write_all(out, head, strlen(head), NULL,
	                                        NULL, &error));
	g_assert_true(g_output_stream_write_all(out, zeros, body_bytes, NULL,
	                                        NULL, &error));
	g_assert_no_error(error);

	g_input_stream_read_async(
		g_io_stream_get_input_stream(G_IO_STREAM(connection)), reply.buffer,
		sizeof(reply.buffer) - 1, G_PRIORITY_DEFAULT, cancellable,
		on_raw_read, &reply);
	deadline = g_timeout_source_new_seconds(5);
	g_source_set_callback(deadline, on_raw_deadline, &reply, NULL);
	g_source_attach(deadline, NULL);

	while (!reply.done && !reply.timed_out)
		g_main_context_iteration(NULL, TRUE);

	g_source_destroy(deadline);
	g_source_unref(deadline);

	if (!reply.done) {
		g_cancellable_cancel(cancellable);
		while (!reply.done)
			g_main_context_iteration(NULL, TRUE);
		return g_strdup("");
	}

	if (reply.count <= 0)
		return g_strdup("");

	reply.buffer[reply.count] = '\0';
	end = strstr(reply.buffer, "\r\n");
	if (end != NULL)
		*end = '\0';
	return g_strdup(reply.buffer);
}

/*
 * Anything in any gated box can reach the broker, so a request it would
 * refuse must be refused before its body is read: a 600 MB POST with no
 * token used to be answered 401 only after the daemon had read all of
 * it.  Here the body is declared at a gigabyte and only 64 KiB is sent;
 * the answer has to arrive anyway.  An accepted request is held to
 * CLAWT_EGRESS_BROKER_MAX_BODY_BYTES at its headers, an accepted small
 * body still reaches the upstream whole, and a percent-encoded ".."
 * never leaves (VENTURE #906 item 12).
 */
static void
test_broker_bounds_bodies(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-egress-XXXXXX", NULL);
	g_autofree gchar *upstream_path = g_build_filename(dir, "up.sock", NULL);
	g_autofree gchar *broker_path = g_build_filename(dir, "broker.sock",
	                                                 NULL);
	g_autoptr(ClawtEgressBroker) broker = clawt_egress_broker_new(NULL);
	g_autoptr(SoupServer) server = soup_server_new(NULL, NULL);
	g_autoptr(GSocketAddress) up_address = NULL;
	g_autoptr(GSocketAddress) broker_address = NULL;
	g_autoptr(SoupSession) outbound = NULL;
	g_autoptr(SoupSession) agent = NULL;
	g_autoptr(GPtrArray) grants = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *token = NULL;
	g_autofree gchar *no_token = NULL;
	g_autofree gchar *too_big = NULL;
	g_autofree gchar *head = NULL;
	g_autofree gchar *climbed = NULL;
	g_autoptr(SoupMessage) post = NULL;
	g_autoptr(GBytes) payload = NULL;
	g_autofree gchar *url = NULL;
	ClawtEgressGrant *grant;
	Upstream upstream = { 0 };
	Sent sent = { 0 };
	guint watchdog;

	up_address = g_unix_socket_address_new(upstream_path);
	soup_server_add_handler(server, NULL, upstream_handler, &upstream, NULL);
	g_assert_true(soup_server_listen(server, up_address, 0, &error));
	g_assert_no_error(error);

	grant = g_new0(ClawtEgressGrant, 1);
	grant->name = g_strdup("anthropic");
	grant->upstream = g_strdup("http://upstream.test/team-a");
	grant->headers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                       g_free);
	g_hash_table_insert(grant->headers, g_strdup("x-api-key"),
	                    g_strdup("sk-ant-real"));
	grants = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_egress_grant_free);
	g_ptr_array_add(grants, grant);

	token = clawt_egress_broker_mint_token(&error);
	g_assert_no_error(error);
	clawt_egress_broker_register(broker, "kudu", token, grants);

	outbound = soup_session_new_with_options("remote-connectable",
	                                         up_address, NULL);
	clawt_egress_broker_set_session(broker, outbound);
	g_assert_true(clawt_egress_broker_listen(broker, broker_path, &error));
	g_assert_no_error(error);

	/* No token, a gigabyte declared: 401 at the headers. */
	no_token = raw_status_before_body(broker_path,
		"POST /anthropic/v1/messages HTTP/1.1\r\n"
		"Host: x\r\n"
		"Content-Length: 1073741824\r\n\r\n", 65536);
	g_assert_cmpstr(no_token, ==, "HTTP/1.1 401 Unauthorized");

	/* A good token and a body over the ceiling: 413 at the headers. */
	head = g_strdup_printf(
		"POST /anthropic/v1/messages HTTP/1.1\r\n"
		"Host: x\r\n"
		"X-Api-Key: %s\r\n"
		"Content-Length: %u\r\n\r\n", token,
		CLAWT_EGRESS_BROKER_MAX_BODY_BYTES + 1u);
	too_big = raw_status_before_body(broker_path, head, 65536);
	g_assert_cmpstr(too_big, ==, "HTTP/1.1 413 Content Too Large");
	g_assert_cmpuint(upstream.requests, ==, 0);

	/* The control: an accepted body arrives upstream whole. */
	broker_address = g_unix_socket_address_new(broker_path);
	agent = soup_session_new_with_options("remote-connectable",
	                                      broker_address, NULL);
	url = g_strdup("http://127.0.0.1:3129/anthropic/v1/messages");
	post = soup_message_new("POST", url);
	soup_message_headers_append(soup_message_get_request_headers(post),
	                            "X-Api-Key", token);
	payload = g_bytes_new_take(g_malloc0(100000), 100000);
	soup_message_set_request_body_from_bytes(post, "application/json",
	                                         payload);
	soup_session_send_and_read_async(agent, post, G_PRIORITY_DEFAULT, NULL,
	                                 on_broker_answered, &sent);
	watchdog = g_timeout_add_seconds(10, gate_watchdog, NULL);
	while (!sent.done)
		g_main_context_iteration(NULL, TRUE);
	g_source_remove(watchdog);
	g_clear_pointer(&sent.body, g_bytes_unref);
	g_assert_cmpuint(soup_message_get_status(post), ==, 200);
	g_assert_cmpuint(upstream.requests, ==, 1);
	g_assert_cmpstr(upstream.last_path, ==, "/team-a/v1/messages");
	g_assert_cmpuint(upstream.last_body_length, ==, 100000);

	/* "%2e%2e" climbs above the pin as surely as ".." does. */
	g_assert_cmpuint(broker_get(agent, "/anthropic/v1/%2e%2e/%2E%2e/x",
	                            token, &climbed), !=, 200);
	g_assert_cmpuint(upstream.requests, ==, 1);

	clawt_egress_broker_stop(broker);
	soup_server_disconnect(server);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_free(upstream.last_path);
	g_free(upstream.last_key);
	clawt_test_remove_tree(dir);
}

static void
test_client_words(void)
{
	g_autofree gchar *gated = clawt_egress_status_line("gated", 3);
	g_autofree gchar *open = clawt_egress_status_line("open", 0);
	g_autofree gchar *line = clawt_egress_refusal_line(
		"rebind.example", 443, "127.0.0.1", "loopback");
	g_autoptr(GEnumClass) klass =
		g_type_class_ref(CLAWT_TYPE_RUNTIME_NETWORK);
	guint i;

	g_assert_cmpstr(gated, ==, "egress: gated (3 refused today)");
	g_assert_cmpstr(open, ==, "egress: open");
	g_assert_cmpstr(line, ==, "rebind.example:443 (127.0.0.1) -- loopback");

	/* Every choice has a name and a line, walked from the enum. */
	for (i = 0; i < klass->n_values; i++) {
		const gchar *nick = klass->values[i].value_nick;

		g_assert_cmpstr(clawt_egress_network_choice_label(nick), !=, nick);
		g_assert_nonnull(clawt_egress_network_choice_explanation(nick));
	}

	/* Greyed without the sandbox; the shadow reason when it was set. */
	g_assert_null(clawt_egress_network_notice("gated", "bwrap"));
	g_assert_nonnull(clawt_egress_network_notice("open", "none"));
	g_assert_nonnull(strstr(clawt_egress_network_notice("gated", "none"),
	                        "shadow"));
}

/* ── The broker ──────────────────────────────────────────────────── */

static GHashTable *
environment_with(
	const gchar *first,
	...
){
	GHashTable *out = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                        g_free);
	const gchar *name;
	va_list args;

	va_start(args, first);

	for (name = first; name != NULL; name = va_arg(args, const gchar *))
		g_hash_table_insert(out, g_strdup(name),
		                    g_strdup(va_arg(args, const gchar *)));

	va_end(args);

	return out;
}

static ClawtEgressKey *
find_key(
	ClawtEgressBrokerPlan *plan,
	const gchar           *name
){
	guint i;

	for (i = 0; i < plan->keys->len; i++) {
		ClawtEgressKey *key = g_ptr_array_index(plan->keys, i);

		if (g_strcmp0(key->name, name) == 0)
			return key;
	}

	return NULL;
}

/* The negative: the real key is nowhere in what the agent is handed. */
static void
assert_absent(
	GHashTable  *environment,
	const gchar *secret
){
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	g_hash_table_iter_init(&iter, environment);

	while (g_hash_table_iter_next(&iter, &key, &value))
		if (strstr(value, secret) != NULL || strstr(key, secret) != NULL)
			g_error("%s carries the real key", (const gchar *)key);
}

static void
test_broker_plan(void)
{
	g_autoptr(GHashTable) env = environment_with(
		"ANTHROPIC_API_KEY", "sk-ant-real",
		"GITHUB_TOKEN", "ghp-real",
		"AGENT_FLAVOUR", "salty",
		NULL);
	g_autoptr(ClawtEgressBrokerPlan) plan = NULL;
	ClawtEgressGrant *grant;
	ClawtEgressKey *key;

	plan = clawt_egress_broker_plan(env, "claude-code",
	                                CLAWT_RUNTIME_NETWORK_GATED,
	                                "clawt-broker-token");

	g_assert_cmpstr(g_hash_table_lookup(plan->environment,
	                                    "ANTHROPIC_API_KEY"), ==,
	                "clawt-broker-token");
	g_assert_cmpstr(g_hash_table_lookup(plan->environment,
	                                    "ANTHROPIC_BASE_URL"), ==,
	                "http://127.0.0.1:3129/anthropic");
	g_assert_cmpstr(g_hash_table_lookup(plan->environment, "AGENT_FLAVOUR"),
	                ==, "salty");
	assert_absent(plan->environment, "sk-ant-real");

	g_assert_cmpuint(plan->grants->len, ==, 1);
	grant = g_ptr_array_index(plan->grants, 0);
	g_assert_cmpstr(grant->name, ==, "anthropic");
	g_assert_cmpstr(grant->upstream, ==, "https://api.anthropic.com");
	g_assert_cmpstr(g_hash_table_lookup(grant->headers, "x-api-key"), ==,
	                "sk-ant-real");

	g_assert_true(clawt_egress_broker_plan_is_brokered(plan,
	                                                   "ANTHROPIC_API_KEY"));

	/* Not every key: one with no base URL is passed and named. */
	key = find_key(plan, "GITHUB_TOKEN");
	g_assert_nonnull(key);
	g_assert_nonnull(key->reason);
	g_assert_false(clawt_egress_broker_plan_is_brokered(plan,
	                                                    "GITHUB_TOKEN"));
	g_assert_cmpstr(g_hash_table_lookup(plan->environment, "GITHUB_TOKEN"),
	                ==, "ghp-real");
	g_assert_null(find_key(plan, "AGENT_FLAVOUR"));
}

static void
test_broker_plan_unbrokered(void)
{
	g_autoptr(GHashTable) env = environment_with(
		"ANTHROPIC_API_KEY", "sk-ant-real", NULL);
	g_autoptr(GHashTable) custom = environment_with(
		"ANTHROPIC_API_KEY", "sk-ant-real",
		"ANTHROPIC_BASE_URL", "https://llm.example.com/anthropic", NULL);
	g_autoptr(GHashTable) cleartext = environment_with(
		"ANTHROPIC_API_KEY", "sk-ant-real",
		"ANTHROPIC_BASE_URL", "http://llm.example.com", NULL);
	g_autoptr(GHashTable) openai = environment_with(
		"OPENAI_API_KEY", "sk-openai-real", NULL);
	ClawtEgressBrokerPlan *plan;

	/* An open network brokers nothing, and says why. */
	plan = clawt_egress_broker_plan(env, "claude-code",
	                                CLAWT_RUNTIME_NETWORK_OPEN, "t");
	g_assert_cmpuint(plan->grants->len, ==, 0);
	g_assert_cmpstr(g_hash_table_lookup(plan->environment,
	                                    "ANTHROPIC_API_KEY"), ==,
	                "sk-ant-real");
	g_assert_nonnull(strstr(find_key(plan, "ANTHROPIC_API_KEY")->reason,
	                        "open"));
	clawt_egress_broker_plan_free(plan);

	/* A CLI that does not read the base URL cannot be brokered. */
	plan = clawt_egress_broker_plan(env, "cursor",
	                                CLAWT_RUNTIME_NETWORK_GATED, "t");
	g_assert_cmpuint(plan->grants->len, ==, 0);
	g_assert_nonnull(strstr(find_key(plan, "ANTHROPIC_API_KEY")->reason,
	                        "ANTHROPIC_BASE_URL"));
	clawt_egress_broker_plan_free(plan);

	/* An operator's https endpoint is pinned instead of the provider's. */
	plan = clawt_egress_broker_plan(custom, "claude-code",
	                                CLAWT_RUNTIME_NETWORK_NONE, "t");
	g_assert_cmpuint(plan->grants->len, ==, 1);
	g_assert_cmpstr(((ClawtEgressGrant *)g_ptr_array_index(plan->grants, 0))
	                ->upstream, ==, "https://llm.example.com/anthropic");
	g_assert_cmpstr(g_hash_table_lookup(plan->environment,
	                                    "ANTHROPIC_BASE_URL"), ==,
	                "http://127.0.0.1:3129/anthropic");
	assert_absent(plan->environment, "sk-ant-real");
	clawt_egress_broker_plan_free(plan);

	/* ...and a cleartext one is not sent the real key. */
	plan = clawt_egress_broker_plan(cleartext, "claude-code",
	                                CLAWT_RUNTIME_NETWORK_GATED, "t");
	g_assert_cmpuint(plan->grants->len, ==, 0);
	g_assert_nonnull(find_key(plan, "ANTHROPIC_API_KEY")->reason);
	clawt_egress_broker_plan_free(plan);

	/* Codex's key, as a bearer token, with /v1 in the pin. */
	plan = clawt_egress_broker_plan(openai, "codex-cli",
	                                CLAWT_RUNTIME_NETWORK_GATED, "t");
	g_assert_cmpuint(plan->grants->len, ==, 1);
	{
		ClawtEgressGrant *grant = g_ptr_array_index(plan->grants, 0);

		g_assert_cmpstr(grant->upstream, ==, "https://api.openai.com/v1");
		g_assert_cmpstr(g_hash_table_lookup(grant->headers,
		                                    "authorization"), ==,
		                "Bearer sk-openai-real");
	}
	assert_absent(plan->environment, "sk-openai-real");
	clawt_egress_broker_plan_free(plan);

	/* With no token the key is dropped, never left in place. */
	plan = clawt_egress_broker_plan(env, "claude-code",
	                                CLAWT_RUNTIME_NETWORK_GATED, NULL);
	g_assert_false(g_hash_table_contains(plan->environment,
	                                     "ANTHROPIC_API_KEY"));
	clawt_egress_broker_plan_free(plan);

	/* No key at all -- an OAuth login -- is nothing to broker. */
	plan = clawt_egress_broker_plan(NULL, "claude-code",
	                                CLAWT_RUNTIME_NETWORK_GATED, "t");
	g_assert_cmpuint(plan->keys->len, ==, 0);
	g_assert_cmpuint(plan->grants->len, ==, 0);
	clawt_egress_broker_plan_free(plan);
}

static gboolean
headers_contain(
	SoupMessageHeaders *headers,
	const gchar        *needle
){
	SoupMessageHeadersIter iter;
	const gchar *name;
	const gchar *value;

	soup_message_headers_iter_init(&iter, headers);

	while (soup_message_headers_iter_next(&iter, &name, &value))
		if (strstr(value, needle) != NULL)
			return TRUE;

	return FALSE;
}

static void
test_broker_token_swap(void)
{
	g_autoptr(ClawtEgressBroker) broker = clawt_egress_broker_new(NULL);
	g_autoptr(GHashTable) env = environment_with(
		"ANTHROPIC_API_KEY", "sk-ant-real", NULL);
	g_autoptr(ClawtEgressBrokerPlan) plan = NULL;
	g_autofree gchar *token = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *agent = NULL;
	g_autoptr(GHashTable) credentials = NULL;
	g_autoptr(GError) error = NULL;
	SoupMessageHeaders *in;
	SoupMessageHeaders *out;
	guint status = 0;

	token = clawt_egress_broker_mint_token(&error);
	g_assert_no_error(error);
	g_assert_true(g_str_has_prefix(token, "clawt-broker-"));
	g_assert_cmpuint(strlen(token), >, 40);

	plan = clawt_egress_broker_plan(env, "claude-code",
	                                CLAWT_RUNTIME_NETWORK_GATED, token);
	clawt_egress_broker_register(broker, "kudu", token, plan->grants);

	in = soup_message_headers_new(SOUP_MESSAGE_HEADERS_REQUEST);
	soup_message_headers_append(in, "X-Api-Key", token);
	soup_message_headers_append(in, "Host", "127.0.0.1:3129");
	soup_message_headers_append(in, "Cookie", "session=leak");
	soup_message_headers_append(in, "Anthropic-Version", "2023-06-01");
	soup_message_headers_append(in, "Connection", "keep-alive");

	g_assert_true(clawt_egress_broker_authorize(
		broker, "/anthropic/v1/messages", "beta=true", in, &url,
		&credentials, &agent, &status, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(url, ==,
	                "https://api.anthropic.com/v1/messages?beta=true");
	g_assert_cmpstr(agent, ==, "kudu");
	g_assert_cmpuint(status, ==, 200);

	out = soup_message_headers_new(SOUP_MESSAGE_HEADERS_REQUEST);
	clawt_egress_broker_copy_headers(in, out, credentials);

	g_assert_cmpstr(soup_message_headers_get_one(out, "x-api-key"), ==,
	                "sk-ant-real");
	g_assert_cmpstr(soup_message_headers_get_one(out, "Anthropic-Version"),
	                ==, "2023-06-01");
	g_assert_null(soup_message_headers_get_one(out, "Host"));
	g_assert_null(soup_message_headers_get_one(out, "Cookie"));
	g_assert_null(soup_message_headers_get_one(out, "Connection"));
	g_assert_false(headers_contain(out, token));

	/* A bearer token works the same way. */
	{
		SoupMessageHeaders *bearer =
			soup_message_headers_new(SOUP_MESSAGE_HEADERS_REQUEST);
		g_autofree gchar *auth = g_strdup_printf("Bearer %s", token);
		g_autofree gchar *again = NULL;
		g_autoptr(GHashTable) creds = NULL;

		soup_message_headers_append(bearer, "Authorization", auth);
		g_assert_true(clawt_egress_broker_authorize(
			broker, "/anthropic", NULL, bearer, &again, &creds, NULL,
			NULL, NULL));
		g_assert_cmpstr(again, ==, "https://api.anthropic.com");
		soup_message_headers_unref(bearer);
	}

	/* The wrong token, a grant it was not given, and "..". */
	{
		SoupMessageHeaders *wrong =
			soup_message_headers_new(SOUP_MESSAGE_HEADERS_REQUEST);
		g_autofree gchar *u1 = NULL;
		g_autofree gchar *u2 = NULL;
		g_autofree gchar *u3 = NULL;
		g_autoptr(GHashTable) c1 = NULL;
		g_autoptr(GHashTable) c2 = NULL;
		g_autoptr(GHashTable) c3 = NULL;
		g_autoptr(GError) e1 = NULL;
		g_autoptr(GError) e2 = NULL;
		g_autoptr(GError) e3 = NULL;

		soup_message_headers_append(wrong, "X-Api-Key", "sk-ant-real");
		g_assert_false(clawt_egress_broker_authorize(
			broker, "/anthropic/v1/messages", NULL, wrong, &u1, &c1, NULL,
			&status, &e1));
		g_assert_cmpuint(status, ==, 401);
		g_assert_null(u1);

		g_assert_false(clawt_egress_broker_authorize(
			broker, "/openai/responses", NULL, in, &u2, &c2, NULL, &status,
			&e2));
		g_assert_cmpuint(status, ==, 403);

		g_assert_false(clawt_egress_broker_authorize(
			broker, "/anthropic/v1/../../evil", NULL, in, &u3, &c3, NULL,
			&status, &e3));
		soup_message_headers_unref(wrong);
	}

	/* A new process's token retires the old one; an exit revokes it. */
	{
		g_autofree gchar *fresh = clawt_egress_broker_mint_token(NULL);
		g_autofree gchar *u = NULL;
		g_autoptr(GHashTable) c = NULL;

		g_assert_cmpstr(fresh, !=, token);
		clawt_egress_broker_register(broker, "kudu", fresh, plan->grants);
		g_assert_false(clawt_egress_broker_authorize(
			broker, "/anthropic/v1/messages", NULL, in, &u, &c, NULL,
			&status, NULL));
		g_assert_cmpuint(status, ==, 401);
	}

	clawt_egress_broker_register(broker, "kudu", token, plan->grants);
	clawt_egress_broker_revoke(broker, "kudu");
	{
		g_autofree gchar *u = NULL;
		g_autoptr(GHashTable) c = NULL;

		g_assert_false(clawt_egress_broker_authorize(
			broker, "/anthropic/v1/messages", NULL, in, &u, &c, NULL,
			&status, NULL));
	}

	soup_message_headers_unref(in);
	soup_message_headers_unref(out);
}

/* ── The runtime and the configuration ───────────────────────────── */

typedef struct {
	gchar *base;
	gchar *workspace;
	gchar *state;
	gchar *bin;
	gchar *saved_path;
} Fixture;

static void
write_executable(
	const gchar *path,
	const gchar *text
){
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0755), ==, 0);
}

static void
fixture_setup(
	Fixture *fixture
){
	g_autofree gchar *made = g_dir_make_tmp("clawt-egress-XXXXXX", NULL);

	fixture->base = clawt_canonicalize_missing(made);
	fixture->workspace = g_build_filename(fixture->base, "workspace", NULL);
	fixture->state = g_build_filename(fixture->base, "state", NULL);
	fixture->bin = g_build_filename(fixture->base, "bin", NULL);

	g_assert_cmpint(g_mkdir_with_parents(fixture->workspace, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(fixture->state, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(fixture->bin, 0700), ==, 0);

	{
		g_autofree gchar *bwrap = g_build_filename(fixture->bin, "bwrap",
		                                           NULL);
		g_autofree gchar *relay = g_build_filename(fixture->bin,
		                                           "clawtilla-relay", NULL);
		g_autofree gchar *libreclaw = g_build_filename(fixture->bin,
		                                               "libreclaw", NULL);

		write_executable(bwrap, "#!/bin/sh\nexit 0\n");
		write_executable(relay, "#!/bin/sh\nexit 0\n");
		write_executable(libreclaw, "#!/bin/sh\nexit 0\n");
	}

	/* bubblewrap "installed": the stub is the only one on PATH. */
	fixture->saved_path = g_strdup(g_getenv("PATH"));
	g_setenv("PATH", fixture->bin, TRUE);
}

static void
fixture_teardown(
	Fixture *fixture
){
	if (fixture->saved_path != NULL)
		g_setenv("PATH", fixture->saved_path, TRUE);
	else
		g_unsetenv("PATH");

	clawt_test_remove_tree(fixture->base);

	g_clear_pointer(&fixture->base, g_free);
	g_clear_pointer(&fixture->workspace, g_free);
	g_clear_pointer(&fixture->state, g_free);
	g_clear_pointer(&fixture->bin, g_free);
	g_clear_pointer(&fixture->saved_path, g_free);
}

static ClawtConfig *
load(
	Fixture     *fixture,
	const gchar *top_extra,
	const gchar *agent_extra
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = g_strdup_printf(
		"daemon:\n"
		"  state_dir: \"%s\"\n"
		"%s"
		"agents:\n"
		"  - id: boxed\n"
		"    workspace: \"%s\"\n"
		"%s",
		fixture->state, top_extra != NULL ? top_extra : "",
		fixture->workspace, agent_extra != NULL ? agent_extra : "");
	ClawtConfig *config = clawt_config_load_from_string(yaml, &error);

	g_assert_no_error(error);
	g_assert_nonnull(config);

	return config;
}

/* The value of NAME in an environment array, or NULL. */
static const gchar *
env_value(
	GStrv        env,
	const gchar *name
){
	gsize length = strlen(name);
	guint i;

	for (i = 0; env[i] != NULL; i++)
		if (strncmp(env[i], name, length) == 0 && env[i][length] == '=')
			return env[i] + length + 1;

	return NULL;
}

static gint
index_of(
	GStrv        argv,
	const gchar *word
){
	guint i;

	for (i = 0; argv[i] != NULL; i++)
		if (g_strcmp0(argv[i], word) == 0)
			return (gint)i;

	return -1;
}

/*
 * Gated without the sandbox is a shadow with the reason, never an agent
 * on the open network; an unknown value is reported, not read as open.
 */
static void
test_gated_without_bwrap_is_refused(void)
{
	Fixture fixture = { 0 };
	ClawtConfig *config;
	ClawtAgentConfig *agent;

	fixture_setup(&fixture);

	config = load(&fixture, NULL, "    runtime:\n      network: gated\n");
	agent = clawt_config_get_agent(config, "boxed");
	g_assert_true(clawt_agent_config_is_shadow(agent));
	g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(agent),
	                        "runtime.confine: bwrap"));
	g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(agent),
	                        "not run on an open network"));
	g_object_unref(config);

	config = load(&fixture, NULL, "    runtime:\n      network: closed\n");
	agent = clawt_config_get_agent(config, "boxed");
	g_assert_true(clawt_agent_config_is_shadow(agent));
	g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(agent),
	                        "unknown runtime.network"));
	g_object_unref(config);

	/* With the sandbox (a stub bwrap on PATH) it is a working agent. */
	config = load(&fixture, NULL,
	              "    runtime:\n      confine: bwrap\n      network: gated\n");
	agent = clawt_config_get_agent(config, "boxed");
	g_assert_false(clawt_agent_config_is_shadow(agent));
	g_object_unref(config);

	/* Through defaults.confine too: the relation is effective values. */
	config = load(&fixture, "defaults:\n  confine: bwrap\n",
	              "    runtime:\n      network: none\n");
	agent = clawt_config_get_agent(config, "boxed");
	g_assert_false(clawt_agent_config_is_shadow(agent));
	g_object_unref(config);

	/* Open is the default, and needs nothing. */
	config = load(&fixture, NULL, NULL);
	agent = clawt_config_get_agent(config, "boxed");
	g_assert_false(clawt_agent_config_is_shadow(agent));
	g_assert_cmpint(clawt_agent_config_get_enum(agent, "runtime.network"),
	                ==, CLAWT_RUNTIME_NETWORK_OPEN);
	g_object_unref(config);

	fixture_teardown(&fixture);
}

/* A bad egress.allow is a warning that opens nothing, not a dead fleet. */
static void
test_bad_allowlist_is_a_warning(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	GPtrArray *warnings;
	gboolean found = FALSE;
	guint i;

	fixture_setup(&fixture);

	config = load(&fixture,
	              "egress:\n  allow:\n    - 169.254.169.254\n", NULL);
	warnings = clawt_config_get_warnings(config);

	for (i = 0; warnings != NULL && i < warnings->len; i++)
		if (strstr(g_ptr_array_index(warnings, i), "egress.allow") != NULL)
			found = TRUE;

	g_assert_true(found);

	fixture_teardown(&fixture);
}

static ClawtProcessRuntime *
gated_runtime(
	Fixture             *fixture,
	ClawtConfig         *config,
	GHashTable          *env,
	ClawtEgressBroker   *broker,
	const gchar         *gate_socket,
	ClawtRuntimeNetwork  network
){
	ClawtAgentConfig *agent = clawt_config_get_agent(config, "boxed");
	g_autoptr(ClawtSandbox) sandbox = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *config_path =
		g_build_filename(fixture->state, "config.yaml", NULL);
	g_autofree gchar *binary = g_build_filename(fixture->bin, "libreclaw",
	                                            NULL);
	g_autofree gchar *relay = g_build_filename(fixture->bin,
	                                           "clawtilla-relay", NULL);
	ClawtProcessRuntime *runtime;

	g_assert_true(g_file_set_contents(config_path, "", 0, NULL));

	runtime = clawt_process_runtime_new(agent, config_path);
	clawt_process_runtime_set_binary(runtime, binary);
	clawt_process_runtime_set_relay_binary(runtime, relay);

	if (env != NULL)
		clawt_process_runtime_set_environment(runtime, env);

	sandbox = clawt_agent_confine_build(agent, fixture->state, NULL, NULL,
	                                    NULL, &error);
	g_assert_no_error(error);
	clawt_process_runtime_set_sandbox(runtime, sandbox);
	clawt_process_runtime_set_egress(runtime, network, gate_socket, broker);

	return runtime;
}

/*
 * The whole gated command as data: a namespace of its own, the relay
 * bridging the gate and the broker, the proxy variables, and -- the
 * point of the broker -- a token where the key was.
 */
static void
test_prepare_gated(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(ClawtProcessRuntime) runtime = NULL;
	g_autoptr(ClawtEgressBroker) broker = NULL;
	g_autoptr(GHashTable) env_in = environment_with(
		"ANTHROPIC_API_KEY", "sk-ant-real", NULL);
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) argv = NULL;
	g_auto(GStrv) env = NULL;
	g_autofree gchar *gate = NULL;
	g_autofree gchar *broker_socket = NULL;
	g_autofree gchar *relay = NULL;
	g_autofree gchar *forward_gate = NULL;
	g_autofree gchar *forward_broker = NULL;
	gint separator;
	gint at;
	guint i;

	fixture_setup(&fixture);

	config = load(&fixture, NULL,
	              "    runtime:\n      confine: bwrap\n      network: gated\n");

	/*
	 * Paths only: neither socket is bound.  The broker is "listening"
	 * as far as prepare() can tell by being given a socket path, which
	 * is the one thing it reads; the real listen is in the integration
	 * test.
	 */
	/* Outside the agent's state directory, as the daemon's are. */
	gate = g_build_filename(fixture.base, "egress", "gate.sock", NULL);
	broker_socket = g_build_filename(fixture.base, "egress", "broker.sock",
	                                 NULL);
	g_assert_cmpint(g_mkdir_with_parents(gate, 0700), ==, 0);
	g_assert_cmpint(g_rmdir(gate), ==, 0);
	g_assert_true(g_file_set_contents(gate, "", 0, NULL));
	broker = clawt_egress_broker_new(NULL);
	g_assert_true(clawt_egress_broker_listen(broker, broker_socket, &error));
	g_assert_no_error(error);

	runtime = gated_runtime(&fixture, config, env_in, broker, gate,
	                        CLAWT_RUNTIME_NETWORK_GATED);

	g_assert_true(clawt_process_runtime_prepare(runtime, &argv, &env,
	                                            &error));
	g_assert_no_error(error);

	/* Its own namespace. */
	separator = index_of(argv, "--");
	g_assert_cmpint(separator, >, 0);
	at = index_of(argv, "--unshare-net");
	g_assert_cmpint(at, >, 0);
	g_assert_cmpint(at, <, separator);

	/* The relay runs libreclaw, bridging both sockets. */
	relay = g_build_filename(fixture.bin, "clawtilla-relay", NULL);
	g_assert_cmpstr(argv[separator + 1], ==, relay);
	forward_gate = g_strdup_printf("127.0.0.1:3128=%s", gate);
	forward_broker = g_strdup_printf("127.0.0.1:3129=%s", broker_socket);
	g_assert_cmpint(index_of(argv, forward_gate), >, separator);
	g_assert_cmpint(index_of(argv, forward_broker), >, separator);

	/* Both sockets bound into the box, before the separator. */
	at = index_of(argv, gate);
	g_assert_cmpint(at, >, 0);
	g_assert_cmpint(at, <, separator);
	at = index_of(argv, broker_socket);
	g_assert_cmpint(at, >, 0);
	g_assert_cmpint(at, <, separator);

	/* The proxy, both spellings, and the broker kept off it. */
	g_assert_cmpstr(env_value(env, "HTTPS_PROXY"), ==,
	                "http://127.0.0.1:3128");
	g_assert_cmpstr(env_value(env, "http_proxy"), ==,
	                "http://127.0.0.1:3128");
	g_assert_nonnull(strstr(env_value(env, "NO_PROXY"), "127.0.0.1"));
	g_assert_cmpstr(env_value(env, "ANTHROPIC_BASE_URL"), ==,
	                "http://127.0.0.1:3129/anthropic");

	/* The real key is nowhere: not in the environment, not in argv. */
	for (i = 0; env[i] != NULL; i++)
		g_assert_null(strstr(env[i], "sk-ant-real"));

	for (i = 0; argv[i] != NULL; i++)
		g_assert_null(strstr(argv[i], "sk-ant-real"));

	/* ...and what is there is a token the broker accepts. */
	{
		const gchar *token = env_value(env, "ANTHROPIC_API_KEY");
		SoupMessageHeaders *headers =
			soup_message_headers_new(SOUP_MESSAGE_HEADERS_REQUEST);
		g_autofree gchar *url = NULL;
		g_autoptr(GHashTable) credentials = NULL;
		g_autofree gchar *agent = NULL;

		g_assert_true(g_str_has_prefix(token, "clawt-broker-"));
		soup_message_headers_append(headers, "X-Api-Key", token);
		g_assert_true(clawt_egress_broker_authorize(
			broker, "/anthropic/v1/messages", NULL, headers, &url,
			&credentials, &agent, NULL, &error));
		g_assert_cmpstr(agent, ==, "boxed");
		g_assert_cmpstr(g_hash_table_lookup(credentials, "x-api-key"), ==,
		                "sk-ant-real");
		soup_message_headers_unref(headers);
	}

	/* A second start mints a new token and the first stops working. */
	{
		g_auto(GStrv) again_argv = NULL;
		g_auto(GStrv) again_env = NULL;
		const gchar *first = env_value(env, "ANTHROPIC_API_KEY");

		g_assert_true(clawt_process_runtime_prepare(runtime, &again_argv,
		                                            &again_env, NULL));
		g_assert_cmpstr(env_value(again_env, "ANTHROPIC_API_KEY"), !=,
		                first);
	}

	g_clear_object(&runtime);
	clawt_egress_broker_stop(broker);
	fixture_teardown(&fixture);
}

/*
 * none: the broker's port only, no proxy variables -- and an agent with
 * nothing to broker gets no broker forward at all.
 */
static void
test_prepare_none(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(ClawtProcessRuntime) runtime = NULL;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) argv = NULL;
	g_auto(GStrv) env = NULL;
	guint i;

	fixture_setup(&fixture);

	config = load(&fixture, NULL,
	              "    runtime:\n      confine: bwrap\n      network: none\n");
	runtime = gated_runtime(&fixture, config, NULL, NULL, NULL,
	                        CLAWT_RUNTIME_NETWORK_NONE);

	g_assert_true(clawt_process_runtime_prepare(runtime, &argv, &env,
	                                            &error));
	g_assert_no_error(error);
	g_assert_cmpint(index_of(argv, "--unshare-net"), >, 0);
	g_assert_null(env_value(env, "HTTPS_PROXY"));

	for (i = 0; argv[i] != NULL; i++)
		g_assert_false(g_str_has_prefix(argv[i], "127.0.0.1:"));

	fixture_teardown(&fixture);
}

/*
 * Refusals, never a downgrade: no sandbox, no relay, no gate socket, or
 * a key to broker with no broker listening.
 */
static void
test_prepare_refuses(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GHashTable) env_in = environment_with(
		"ANTHROPIC_API_KEY", "sk-ant-real", NULL);

	fixture_setup(&fixture);

	config = load(&fixture, NULL,
	              "    runtime:\n      confine: bwrap\n      network: gated\n");

	/* No sandbox. */
	{
		g_autoptr(ClawtProcessRuntime) runtime =
			gated_runtime(&fixture, config, NULL, NULL, "/x/gate.sock",
			              CLAWT_RUNTIME_NETWORK_GATED);
		g_autoptr(GError) error = NULL;
		g_auto(GStrv) argv = NULL;
		g_auto(GStrv) env = NULL;

		clawt_process_runtime_set_sandbox(runtime, NULL);
		g_assert_false(clawt_process_runtime_prepare(runtime, &argv, &env,
		                                             &error));
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
		g_assert_null(argv);
	}

	/* No relay anywhere. */
	{
		g_autoptr(ClawtProcessRuntime) runtime =
			gated_runtime(&fixture, config, NULL, NULL, "/x/gate.sock",
			              CLAWT_RUNTIME_NETWORK_GATED);
		g_autoptr(GError) error = NULL;
		g_auto(GStrv) argv = NULL;
		g_auto(GStrv) env = NULL;
		g_autofree gchar *missing =
			g_build_filename(fixture.base, "no-such-relay", NULL);

		clawt_process_runtime_set_relay_binary(runtime, missing);
		g_assert_false(clawt_process_runtime_prepare(runtime, &argv, &env,
		                                             &error));
	}

	/* Gated with no gate socket. */
	{
		g_autoptr(ClawtProcessRuntime) runtime =
			gated_runtime(&fixture, config, NULL, NULL, NULL,
			              CLAWT_RUNTIME_NETWORK_GATED);
		g_autoptr(GError) error = NULL;
		g_auto(GStrv) argv = NULL;
		g_auto(GStrv) env = NULL;

		g_assert_false(clawt_process_runtime_prepare(runtime, &argv, &env,
		                                             &error));
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
	}

	/* A key to broker and no broker: refused, not handed over. */
	{
		g_autoptr(ClawtProcessRuntime) runtime =
			gated_runtime(&fixture, config, env_in, NULL, "/x/gate.sock",
			              CLAWT_RUNTIME_NETWORK_GATED);
		g_autoptr(GError) error = NULL;
		g_auto(GStrv) argv = NULL;
		g_auto(GStrv) env = NULL;

		g_assert_false(clawt_process_runtime_prepare(runtime, &argv, &env,
		                                             &error));
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
		g_assert_null(env);
	}

	fixture_teardown(&fixture);
}

/*
 * A brokered credential is not written to the credentials directory,
 * which the box binds read-write: a key in a file there is a key the
 * agent can read.
 */
static void
test_brokered_credential_not_written(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *secret = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *anthropic = NULL;
	g_autofree gchar *github = NULL;
	g_autofree gchar *agent_state = NULL;
	ClawtAgentConfig *agent;

	fixture_setup(&fixture);

	secret = g_build_filename(fixture.base, "secret", NULL);
	g_assert_true(g_file_set_contents(secret, "sk-ant-real", -1, NULL));

	yaml = g_strdup_printf(
		"    runtime:\n      confine: bwrap\n      network: gated\n"
		"    credentials:\n"
		"      anthropic_api_key: {file: \"%s\"}\n"
		"      github_token: {file: \"%s\"}\n", secret, secret);
	config = load(&fixture, "defaults:\n  workspace_root: \"/nonexistent\"\n",
	              yaml);
	agent = clawt_config_get_agent(config, "boxed");
	g_assert_false(clawt_agent_config_is_shadow(agent));

	agent_state = clawt_config_agent_state_dir(config, "boxed");
	g_assert_true(clawt_config_write_agent_files(
		config, agent, "/nonexistent/agents.sock", NULL, &error));
	g_assert_no_error(error);

	anthropic = g_build_filename(agent_state, "credentials",
	                             "anthropic_api_key", NULL);
	github = g_build_filename(agent_state, "credentials", "github_token",
	                          NULL);

	g_assert_false(g_file_test(anthropic, G_FILE_TEST_EXISTS));
	g_assert_true(g_file_test(github, G_FILE_TEST_EXISTS));

	fixture_teardown(&fixture);
}

/*
 * Render planned from the credentials alone, the runtime from env: and
 * credentials together.  A cleartext ANTHROPIC_BASE_URL in env: makes
 * the runtime keep the key unbrokered (it will not send a real key in
 * clear text), and render, not seeing the base URL, deleted the
 * credential file as brokered: the two answers to one question
 * disagreed (VENTURE #874).  And a lower-case env: key was not even
 * reported as unbrokered.
 */
static void
test_render_and_runtime_plan_alike(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GHashTable) names = NULL;
	g_autoptr(GHashTable) lower = NULL;
	g_autofree gchar *secret = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *anthropic = NULL;
	g_autofree gchar *agent_state = NULL;
	ClawtEgressBrokerPlan *plan;
	ClawtAgentConfig *agent;

	fixture_setup(&fixture);

	secret = g_build_filename(fixture.base, "secret", NULL);
	g_assert_true(g_file_set_contents(secret, "sk-ant-real", -1, NULL));

	yaml = g_strdup_printf(
		"    runtime:\n      confine: bwrap\n      network: gated\n"
		"    env:\n      ANTHROPIC_BASE_URL: \"http://litellm.lan\"\n"
		"    credentials:\n"
		"      anthropic_api_key: {file: \"%s\"}\n", secret);
	config = load(&fixture, "defaults:\n  workspace_root: \"/nonexistent\"\n",
	              yaml);
	agent = clawt_config_get_agent(config, "boxed");

	/* The names the runtime plans from: both halves, upper-cased key. */
	names = clawt_agent_config_broker_names(agent);
	g_assert_cmpstr(g_hash_table_lookup(names, "ANTHROPIC_BASE_URL"), ==,
	                "http://litellm.lan");
	g_assert_true(g_hash_table_contains(names, "ANTHROPIC_API_KEY"));

	agent_state = clawt_config_agent_state_dir(config, "boxed");
	g_assert_true(clawt_config_write_agent_files(
		config, agent, "/nonexistent/agents.sock", NULL, &error));
	g_assert_no_error(error);

	/* Not brokered at runtime, so not deleted at render. */
	anthropic = g_build_filename(agent_state, "credentials",
	                             "anthropic_api_key", NULL);
	g_assert_true(g_file_test(anthropic, G_FILE_TEST_EXISTS));

	/* A lower-case key in env: is reported, not passed over in silence. */
	lower = environment_with("github_token", "ghp-real", NULL);
	plan = clawt_egress_broker_plan(lower, "claude-code",
	                                CLAWT_RUNTIME_NETWORK_GATED, "t");
	g_assert_nonnull(find_key(plan, "github_token"));
	clawt_egress_broker_plan_free(plan);

	fixture_teardown(&fixture);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/egress/policy/table", test_address_table);
	g_test_add_func("/egress/policy/words", test_address_class_words);
	g_test_add_func("/egress/allowlist/permits", test_allowlist);
	g_test_add_func("/egress/allowlist/refuses",
	                test_allowlist_refuses_bad_entries);
	g_test_add_func("/egress/decide", test_decide);
	g_test_add_func("/egress/decide-own-and-on-link",
	                test_decide_own_and_on_link);
	g_test_add_func("/egress/request/connect", test_parse_connect);
	g_test_add_func("/egress/request/websocket", test_parse_websocket);
	g_test_add_func("/egress/answer/head", test_answer_head);
	g_test_add_func("/egress/gate/ends-a-plain-answer",
	                test_gate_ends_a_plain_answer);
	g_test_add_func("/egress/request/plain-http", test_parse_plain_http);
	g_test_add_func("/egress/request/head-end", test_find_head_end);
	g_test_add_func("/egress/gate/refusals-per-agent",
	                test_gate_counts_refusals_per_agent);
	g_test_add_func("/egress/gate/rechecks-the-connected-address",
	                test_gate_rechecks_the_connected_address);
	g_test_add_func("/egress/gate/bounds-idle-connections",
	                test_gate_bounds_idle_connections);
	g_test_add_func("/egress/gate/ends-with-a-closed-client",
	                test_gate_ends_with_a_closed_client);
	g_test_add_func("/egress/gate/ends-with-a-client-closed-later",
	                test_gate_ends_with_a_client_closed_later);
	g_test_add_func("/egress/gate/answers-a-half-closed-client",
	                test_gate_answers_a_half_closed_client);
	g_test_add_func("/egress/gate/cuts-idle-close-to-its-bound",
	                test_gate_cuts_idle_close_to_its_bound);
	g_test_add_func("/egress/gate/resolves-past-a-stuck-agent",
	                test_gate_resolves_past_a_stuck_agent);
	g_test_add_func("/egress/gate/shares-lookup-places",
	                test_gate_shares_lookup_places);
	g_test_add_func("/egress/gate/counts-a-lookup-until-it-ends",
	                test_gate_counts_a_lookup_until_it_ends);
	g_test_add_func("/egress/gate/freed-during-stuck-lookups",
	                test_gate_freed_during_stuck_lookups);
	g_test_add_func("/egress/gate/delivers-what-a-closed-client-sent",
	                test_gate_delivers_what_a_closed_client_sent);
	g_test_add_func("/egress/gate/cuts-a-closed-client-with-a-stuck-server",
	                test_gate_cuts_a_closed_client_with_a_stuck_server);
	g_test_add_func("/egress/gate/shares-a-lookup-of-one-name",
	                test_gate_shares_a_lookup_of_one_name);
	g_test_add_func("/egress/gate/drops-a-waiting-client-that-closed",
	                test_gate_drops_a_waiting_client_that_closed);
	g_test_add_func("/egress/gate/keeps-a-place-for-a-known-name",
	                test_gate_keeps_a_place_for_a_known_name);
	g_test_add_func("/egress/gate/serves-waiting-agents-in-turn",
	                test_gate_serves_waiting_agents_in_turn);
	g_test_add_func("/egress/gate/leaves-no-lookup-thread",
	                test_gate_leaves_no_lookup_thread);
	g_test_add_data_func("/egress/gate/partial-thread-start-1",
	                     GUINT_TO_POINTER(1),
	                     test_gate_survives_a_partial_thread_start);
	g_test_add_data_func("/egress/gate/partial-thread-start-3",
	                     GUINT_TO_POINTER(3),
	                     test_gate_survives_a_partial_thread_start);
	g_test_add_data_func("/egress/gate/partial-thread-start-7",
	                     GUINT_TO_POINTER(7),
	                     test_gate_survives_a_partial_thread_start);
	g_test_add_data_func("/egress/gate/partial-thread-start-11",
	                     GUINT_TO_POINTER(11),
	                     test_gate_survives_a_partial_thread_start);
	g_test_add_func("/egress/gate/next-address",
	                test_gate_falls_through_to_the_next_address);
	g_test_add_func("/egress/clients/words", test_client_words);
	g_test_add_func("/egress/broker/plan", test_broker_plan);
	g_test_add_func("/egress/broker/plan-unbrokered",
	                test_broker_plan_unbrokered);
	g_test_add_func("/egress/broker/token-swap", test_broker_token_swap);
	g_test_add_func("/egress/broker/bounds-bodies",
	                test_broker_bounds_bodies);
	g_test_add_func("/egress/broker/passes-on-a-broken-answer",
	                test_broker_passes_on_a_broken_answer);
	g_test_add_func("/egress/broker/waits-for-a-slow-reader",
	                test_broker_waits_for_a_slow_reader);
	g_test_add_func("/egress/broker/refuses-a-redirect",
	                test_broker_refuses_a_redirect);
	g_test_add_func("/egress/config/gated-needs-bwrap",
	                test_gated_without_bwrap_is_refused);
	g_test_add_func("/egress/config/bad-allowlist",
	                test_bad_allowlist_is_a_warning);
	g_test_add_func("/egress/runtime/gated", test_prepare_gated);
	g_test_add_func("/egress/runtime/none", test_prepare_none);
	g_test_add_func("/egress/runtime/refuses", test_prepare_refuses);
	g_test_add_func("/egress/render/plans-like-the-runtime",
	                test_render_and_runtime_plan_alike);
	g_test_add_func("/egress/render/brokered-credential",
	                test_brokered_credential_not_written);
	g_test_add_func("/egress/quiet-server/direct/long-silence",
	                test_direct_answer_after_long_silence);
	g_test_add_func("/egress/quiet-server/tunnel/short-silence",
	                test_tunnel_answer_after_short_silence);
	g_test_add_func("/egress/quiet-server/plain-http/short-silence",
	                test_plain_http_answer_after_short_silence);
	g_test_add_func("/egress/quiet-server/tunnel/long-silence",
	                test_tunnel_answer_after_long_silence);
	g_test_add_func("/egress/quiet-server/plain-http/long-silence",
	                test_plain_http_answer_after_long_silence);
	g_test_add_func("/egress/real-connector/next-address-after-timeout",
	                test_real_connector_tries_the_next_address);
	g_test_add_func("/egress/real-connector/idle-cuts-half-closed",
	                test_real_connector_idle_cuts_a_half_closed_tunnel);

	return g_test_run();
}
