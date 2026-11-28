/*
 * daemon-condition-services.c - Facts for the service condition leaves
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The daemon's half of the leaves in clawt-condition-leaves.c (crispy,
 * venture, usage, integration, connector).  daemon-condition.c's query
 * hands every fact it does not know to
 * clawt_daemon_condition_service_query(), and that is the only way in.
 *
 * Fleet reads are not decided here.  The leaves call
 * clawt_condition_context_may_fleet() before they ask.
 */

#include "clawtilla.h"

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"
#include "wait/clawt-condition-private.h"

/* ── crispy: which computers may run native code ─────────────────── */

/*
 * Whether @agent_id's computer is one a crispy snippet may run on, and
 * if not, why.
 *
 * A snippet is native code, so the line is drawn at the files, not at
 * the arguments.  A container, a VM and an ssh host do not share the
 * daemon's files.  A host computer does, unless bwrap builds the box: the
 * other confinement modes check the paths a command names, and a
 * compiled snippet names none of them before it opens one.  A display
 * computer is a host computer with a screen and is judged by its host.
 * A distrobox shares the operator's home directory, credentials and
 * all.  No computer at all is no.
 */
static JsonObject *
query_crispy_host(
	ClawtDaemon *self,
	const gchar *agent_id
){
	ClawtAgent *agent = NULL;
	ClawtComputer *computer = NULL;
	ClawtHostComputer *host = NULL;
	JsonObject *fact = json_object_new();
	const gchar *reason = NULL;
	gboolean isolated = FALSE;

	if (self->agents != NULL && agent_id != NULL)
		agent = clawt_agent_manager_get(self->agents, agent_id);

	if (agent != NULL)
		computer = clawt_agent_get_computer(agent);

	if (computer == NULL || CLAWT_IS_NULL_COMPUTER(computer)) {
		reason = "crispy runs on the agent's own computer, and this agent "
		         "has none";
	} else if (CLAWT_IS_CONTAINER_COMPUTER(computer) ||
	           CLAWT_IS_VM_COMPUTER(computer) ||
	           CLAWT_IS_SSH_COMPUTER(computer)) {
		isolated = TRUE;
	} else if (CLAWT_IS_DISTROBOX_COMPUTER(computer)) {
		reason = "crispy does not run in a distrobox: it shares the "
		         "operator's home directory, and a snippet is native code";
	} else {
		if (CLAWT_IS_HOST_COMPUTER(computer))
			host = CLAWT_HOST_COMPUTER(computer);
		else if (CLAWT_IS_DISPLAY_COMPUTER(computer))
			host = clawt_display_computer_get_host(
				CLAWT_DISPLAY_COMPUTER(computer));

		if (host != NULL &&
		    clawt_sandbox_get_mode(clawt_host_computer_get_sandbox(host)) ==
		        CLAWT_CONFINE_BWRAP)
			isolated = TRUE;
		else if (host != NULL)
			reason = "crispy on a host computer needs confine: bwrap; the "
			         "other modes check the paths a command names, and a "
			         "compiled snippet names none";
		else
			reason = "crispy does not know this kind of computer";
	}

	json_object_set_boolean_member(fact, "isolated", isolated);

	if (reason != NULL)
		json_object_set_string_member(fact, "reason", reason);

	return fact;
}

/* ── The way in ──────────────────────────────────────────────────── */

gboolean
clawt_daemon_condition_service_query(
	ClawtDaemon            *self,
	ClawtConditionContext  *ctx,
	const gchar            *kind,
	JsonObject             *fields,
	JsonObject            **out_fact,
	GError                **error
){
	(void)fields;
	(void)error;

	*out_fact = NULL;

	if (g_strcmp0(kind, "crispy_host") == 0) {
		*out_fact = query_crispy_host(
			self, clawt_condition_context_get_agent(ctx));
		return TRUE;
	}

	return FALSE;
}
