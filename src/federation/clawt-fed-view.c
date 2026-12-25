/*
 * clawt-fed-view.c - How a linked fleet is worded, in every client
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "federation/clawt-fed-view.h"

#include <string.h>

static const gchar *
str(
    JsonObject  *o,
    const gchar *name
){
    JsonNode *n = o != NULL ? json_object_get_member(o, name) : NULL;

    if (n == NULL || !JSON_NODE_HOLDS_VALUE(n) || json_node_get_value_type(n) != G_TYPE_STRING)
        return NULL;
    return json_node_get_string(n);
}

static gint64
num(
    JsonObject  *o,
    const gchar *name
){
    JsonNode *n = o != NULL ? json_object_get_member(o, name) : NULL;

    if (n == NULL || !JSON_NODE_HOLDS_VALUE(n) || json_node_get_value_type(n) != G_TYPE_INT64)
        return 0;
    return json_node_get_int(n);
}

gchar *
clawt_fed_peer_title(
    JsonObject *peer
){
    const gchar *alias = str(peer, "alias");
    const gchar *label = str(peer, "label");

    if (label == NULL || *label == '\0' || g_strcmp0(label, alias) == 0)
        return g_strdup(alias != NULL ? alias : "?");
    return g_strdup_printf("%s (%s)", label, alias);
}

gchar *
clawt_fed_peer_summary(
    JsonObject *peer
){
    GString *out;
    ClawtFedTier tier;
    JsonNode *tags_node;
    const gchar *owner = str(peer, "owner");
    const gchar *status = str(peer, "status");
    ClawtFedHealth health;

    if (g_strcmp0(status, "pending") == 0)
        return g_strdup("Waiting for your approval");
    if (g_strcmp0(status, "revoked") == 0)
        return g_strdup("Revoked: this link is over");

    /* Made after the early answers above, which leaked it when it was
     * made at the declaration: one GString per pending or revoked row. */
    out = g_string_new(NULL);
    if (clawt_fed_tier_from_nick(str(peer, "tier"), &tier))
        g_string_append(out, clawt_fed_tier_label(tier));
    if (owner != NULL && *owner != '\0')
        g_string_append_printf(out, " \302\267 %s", owner);
    tags_node = peer != NULL ? json_object_get_member(peer, "tags") : NULL;
    if (tags_node != NULL && JSON_NODE_HOLDS_ARRAY(tags_node)) {
        JsonArray *tags = json_node_get_array(tags_node);
        guint i;
        for (i = 0; tags != NULL && i < json_array_get_length(tags); i++)
            g_string_append_printf(out, "%s#%s", i == 0 ? " \302\267 " : " ",
                                   json_array_get_string_element(tags, i));
    }
    if (clawt_fed_health_from_nick(str(peer, "health"), &health))
        g_string_append_printf(out, " \302\267 %s", clawt_fed_health_label(health));
    if (num(peer, "latency_ms") > 0)
        g_string_append_printf(out, " \302\267 %" G_GINT64_FORMAT " ms", num(peer, "latency_ms"));
    return g_string_free(out, FALSE);
}

const gchar *
clawt_fed_health_glyph(
    const gchar *health
){
    ClawtFedHealth h;

    if (!clawt_fed_health_from_nick(health, &h))
        return "\342\227\214";  /* ◌ */
    switch (h) {
    case CLAWT_FED_HEALTH_LIVE:         return "\342\227\217";  /* ● */
    case CLAWT_FED_HEALTH_DEGRADED:
    case CLAWT_FED_HEALTH_CONNECTING:   return "\342\227\220";  /* ◐ */
    case CLAWT_FED_HEALTH_OFFLINE:
    case CLAWT_FED_HEALTH_INCOMPATIBLE: return "\342\227\213";  /* ○ */
    case CLAWT_FED_HEALTH_REVOKED:      return "\342\234\225";  /* ✕ */
    case CLAWT_FED_HEALTH_PENDING:      return "\342\227\214";  /* ◌ */
    }
    return "\342\227\214";
}

guint
clawt_fed_rules_occurrence(
    JsonArray *rules,
    guint      index
){
    const gchar *rule;
    guint before = 0;
    guint i;

    g_return_val_if_fail(rules != NULL, 0);
    g_return_val_if_fail(index < json_array_get_length(rules), 0);

    rule = json_array_get_string_element(rules, index);
    for (i = 0; i < index; i++)
        if (g_strcmp0(json_array_get_string_element(rules, i), rule) == 0)
            before++;
    return before;
}

JsonNode *
clawt_fed_rules_change(
    JsonNode     *reply,
    const gchar  *drop,
    guint         occurrence,
    const gchar  *added,
    GError      **error
){
    JsonObject *o = clawt_ipc_reply_object(reply);
    JsonNode *member = o != NULL ? json_object_get_member(o, "rules") : NULL;
    JsonArray *list = member != NULL && JSON_NODE_HOLDS_ARRAY(member) ? json_node_get_array(member) : NULL;
    g_autoptr(JsonBuilder) b = NULL;
    gboolean dropped = FALSE;
    guint i;

    /* an empty list here would be written over every rule there is */
    if (list == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                            "The rules could not be read, so nothing was changed.");
        return NULL;
    }

    b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "rules");
    json_builder_begin_array(b);
    for (i = 0; i < json_array_get_length(list); i++) {
        const gchar *rule = json_array_get_string_element(list, i);

        if (drop != NULL && !dropped && g_strcmp0(rule, drop) == 0 &&
            occurrence-- == 0)
            dropped = TRUE;
        else
            json_builder_add_string_value(b, rule);
    }
    if (added != NULL && *added != '\0')
        json_builder_add_string_value(b, added);
    json_builder_end_array(b);
    json_builder_end_object(b);

    if (drop != NULL && !dropped) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                            "That rule was changed or removed somewhere else, so "
                            "nothing was removed. These are the rules now.");
        return NULL;
    }

    return json_builder_get_root(b);
}

gchar *
clawt_fed_audit_line(
    JsonObject *entry,
    gint64      now
){
    g_autoptr(GDateTime) when = g_date_time_new_from_unix_local(num(entry, "time"));
    g_autofree gchar *stamp = NULL;
    const gchar *detail = str(entry, "detail");

    if (when != NULL)
        stamp = g_date_time_format(when, now - num(entry, "time") > 86400 ? "%F %H:%M" : "%H:%M");
    return g_strdup_printf("%s  %s %s %s %s%s%s", stamp != NULL ? stamp : "?",
                           g_strcmp0(str(entry, "direction"), "in") == 0 ? "\342\206\220"
                           : g_strcmp0(str(entry, "direction"), "out") == 0 ? "\342\206\222"
                                                                            : "\302\267",
                           str(entry, "peer") != NULL && *str(entry, "peer") != '\0'
                               ? str(entry, "peer") : "this fleet",
                           str(entry, "kind") != NULL ? str(entry, "kind") : "",
                           str(entry, "outcome") != NULL ? str(entry, "outcome") : "",
                           detail != NULL && *detail != '\0' ? " \342\200\224 " : "",
                           detail != NULL ? detail : "");
}

void
clawt_fed_chip_free(
    ClawtFedChip *chip
){
    if (chip == NULL)
        return;
    g_free(chip->kind);
    g_free(chip->label);
    g_free(chip->term);
    g_free(chip);
}

static void
add_chip(
    GPtrArray   *out,
    GHashTable  *seen,
    const gchar *kind,
    const gchar *label,
    const gchar *term
){
    ClawtFedChip *chip;

    if (g_hash_table_contains(seen, term))
        return;
    g_hash_table_add(seen, g_strdup(term));
    chip = g_new0(ClawtFedChip, 1);
    chip->kind = g_strdup(kind);
    chip->label = g_strdup(label);
    chip->term = g_strdup(term);
    g_ptr_array_add(out, chip);
}

static gint
by_label(
    gconstpointer a,
    gconstpointer b
){
    const ClawtFedChip *ca = *(ClawtFedChip * const *)a;
    const ClawtFedChip *cb = *(ClawtFedChip * const *)b;

    return g_utf8_collate(ca->label, cb->label);
}

GPtrArray *
clawt_fed_filter_chips(
    JsonArray *fleets
){
    GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)clawt_fed_chip_free);
    g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_autoptr(GPtrArray) owners = g_ptr_array_new_with_free_func((GDestroyNotify)clawt_fed_chip_free);
    g_autoptr(GPtrArray) tags = g_ptr_array_new_with_free_func((GDestroyNotify)clawt_fed_chip_free);
    gboolean any_online = FALSE;
    guint n = fleets != NULL ? json_array_get_length(fleets) : 0;
    guint t;
    guint i;

    for (i = 0; i < n; i++) {
        JsonObject *f = json_array_get_object_element(fleets, i);
        if (f != NULL && clawt_fed_selector_matches("online", f))
            any_online = TRUE;
    }
    if (any_online)
        add_chip(out, seen, "online", "Online", "online");

    /* Tiers in the enum's order, only those present. */
    for (t = 0; t < clawt_fed_tier_count(); t++) {
        ClawtFedTier tier = clawt_fed_tier_nth(t);
        g_autofree gchar *term = g_strdup_printf("tier:%s", clawt_fed_tier_nick(tier));
        for (i = 0; i < n; i++) {
            JsonObject *f = json_array_get_object_element(fleets, i);
            if (g_strcmp0(str(f, "tier"), clawt_fed_tier_nick(tier)) == 0) {
                add_chip(out, seen, "tier", clawt_fed_tier_label(tier), term);
                break;
            }
        }
    }

    for (i = 0; i < n; i++) {
        JsonObject *f = json_array_get_object_element(fleets, i);
        const gchar *owner = str(f, "owner");
        JsonNode *tags_node = f != NULL ? json_object_get_member(f, "tags") : NULL;

        /* An owner with a selector character cannot be a glob-safe term. */
        if (owner != NULL && *owner != '\0' && strpbrk(owner, ",+!*?") == NULL) {
            g_autofree gchar *term = g_strdup_printf("owner:%s", owner);
            add_chip(owners, seen, "owner", owner, term);
        }
        if (tags_node != NULL && JSON_NODE_HOLDS_ARRAY(tags_node)) {
            JsonArray *list = json_node_get_array(tags_node);
            guint j;
            for (j = 0; list != NULL && j < json_array_get_length(list); j++) {
                const gchar *tag = json_array_get_string_element(list, j);
                g_autofree gchar *term = g_strdup_printf("tag:%s", tag);
                g_autofree gchar *label = g_strdup_printf("#%s", tag);
                add_chip(tags, seen, "tag", label, term);
            }
        }
    }
    g_ptr_array_sort(owners, by_label);
    g_ptr_array_sort(tags, by_label);
    while (owners->len > 0)
        g_ptr_array_add(out, g_ptr_array_steal_index(owners, 0));
    while (tags->len > 0)
        g_ptr_array_add(out, g_ptr_array_steal_index(tags, 0));
    return out;
}

gboolean
clawt_fed_filter_matches(
    JsonObject  *fleet,
    gchar      **terms,
    gboolean     show_hidden
){
    static const gchar *kinds[] = { "online", "tier:", "owner:", "tag:" };
    JsonNode *hidden = fleet != NULL ? json_object_get_member(fleet, "hidden") : NULL;
    guint k;
    guint i;

    if (fleet == NULL)
        return FALSE;
    if (!show_hidden && hidden != NULL && JSON_NODE_HOLDS_VALUE(hidden)
        && json_node_get_value_type(hidden) == G_TYPE_BOOLEAN && json_node_get_boolean(hidden))
        return FALSE;
    /* Within a kind any term may match; every kind with a term must. */
    for (k = 0; k < G_N_ELEMENTS(kinds); k++) {
        gboolean asked = FALSE;
        gboolean hit = FALSE;
        for (i = 0; terms != NULL && terms[i] != NULL; i++) {
            if (!g_str_has_prefix(terms[i], kinds[k]))
                continue;
            asked = TRUE;
            if (clawt_fed_selector_matches(terms[i], fleet))
                hit = TRUE;
        }
        if (asked && !hit)
            return FALSE;
    }
    return TRUE;
}

const gchar *
clawt_fed_agent_presence(
    JsonObject   *agent,
    const gchar **out_tone
){
    const gchar *state = str(agent, "state");
    JsonNode *busy = agent != NULL ? json_object_get_member(agent, "busy") : NULL;
    gboolean is_busy = busy != NULL && JSON_NODE_HOLDS_VALUE(busy)
        && json_node_get_value_type(busy) == G_TYPE_BOOLEAN && json_node_get_boolean(busy);
    const gchar *tone = "neutral";
    const gchar *word = "unknown";

    if (state == NULL || g_strcmp0(state, "unknown") == 0) {
        word = "unknown";
    } else if (is_busy) {
        word = "working";
        tone = "accent";
    } else if (g_strcmp0(state, "running") == 0) {
        word = "idle";
        tone = "success";
    } else {
        word = "stopped";
    }
    if (out_tone != NULL)
        *out_tone = tone;
    return word;
}

const gchar *
clawt_fed_badge_tone(
    const gchar *tone
){
    if (g_strcmp0(tone, "success") == 0)
        return "good";
    if (g_strcmp0(tone, "accent") == 0)
        return "info";
    if (g_strcmp0(tone, "warning") == 0)
        return "warn";
    if (g_strcmp0(tone, "error") == 0)
        return "bad";
    return "neutral";
}

/* "user" is an operator, not an agent id, and still a valid half of a ref. */
static gboolean
ref_half_ok(
    const gchar *id
){
    return id != NULL && (g_strcmp0(id, "user") == 0 || clawt_is_valid_id(id));
}

gboolean
clawt_fed_ref_parse(
    const gchar  *ref,
    gchar       **out_agent,
    gchar       **out_alias
){
    const gchar *at;
    g_autofree gchar *agent = NULL;

    if (ref == NULL || (at = strchr(ref, '@')) == NULL || strchr(at + 1, '@') != NULL)
        return FALSE;
    agent = g_strndup(ref, (gsize)(at - ref));
    if (!ref_half_ok(agent) || !clawt_is_valid_id(at + 1))
        return FALSE;
    if (out_agent != NULL)
        *out_agent = g_steal_pointer(&agent);
    if (out_alias != NULL)
        *out_alias = g_strdup(at + 1);
    return TRUE;
}

gchar *
clawt_fed_sender_id(
    const gchar *alias,
    const gchar *agent
){
    return g_strdup_printf("fleet:%s:%s", alias, agent);
}

gboolean
clawt_fed_sender_parse(
    const gchar  *sender,
    gchar       **out_alias,
    gchar       **out_agent
){
    g_auto(GStrv) parts = NULL;

    if (sender == NULL || !g_str_has_prefix(sender, "fleet:"))
        return FALSE;
    parts = g_strsplit(sender, ":", -1);
    if (g_strv_length(parts) != 3 || !clawt_is_valid_id(parts[1]) || !ref_half_ok(parts[2]))
        return FALSE;
    if (out_alias != NULL)
        *out_alias = g_strdup(parts[1]);
    if (out_agent != NULL)
        *out_agent = g_strdup(parts[2]);
    return TRUE;
}

gchar *
clawt_fed_room_id(
    const gchar *alias,
    const gchar *local,
    const gchar *remote
){
    return g_strdup_printf("fed:%s:%s:%s", alias, local, remote);
}

gboolean
clawt_fed_room_parse(
    const gchar  *room_id,
    gchar       **out_alias,
    gchar       **out_local,
    gchar       **out_remote
){
    g_auto(GStrv) parts = NULL;

    if (room_id == NULL || !g_str_has_prefix(room_id, "fed:"))
        return FALSE;
    parts = g_strsplit(room_id, ":", -1);
    if (g_strv_length(parts) != 4 || !clawt_is_valid_id(parts[1])
        || !ref_half_ok(parts[2]) || !ref_half_ok(parts[3]))
        return FALSE;
    if (out_alias != NULL)
        *out_alias = g_strdup(parts[1]);
    if (out_local != NULL)
        *out_local = g_strdup(parts[2]);
    if (out_remote != NULL)
        *out_remote = g_strdup(parts[3]);
    return TRUE;
}

gchar *
clawt_fed_fence(
    const gchar *who,
    const gchar *text
){
    g_autofree gchar *escaped = clawt_preamble_escape_all(text != NULL ? text : "");
    g_autofree gchar *label = g_strdup_printf("untrusted-message-from-%s",
                                              who != NULL ? who : "another-fleet");

    return clawt_incident_fence(label, escaped);
}

gchar *
clawt_fed_room_title(
    const gchar *room_id
){
    g_autofree gchar *alias = NULL;
    g_autofree gchar *local = NULL;
    g_autofree gchar *remote = NULL;

    {
        g_autofree gchar *host = NULL;
        g_autofree gchar *room = NULL;

        if (clawt_fed_shared_room_parse(room_id, &host, &room))
            return g_strdup_printf("%s @ %s", room, host);
    }
    if (!clawt_fed_room_parse(room_id, &alias, &local, &remote))
        return NULL;
    return g_strcmp0(local, "user") == 0
        ? g_strdup_printf("%s@%s", remote, alias)
        : g_strdup_printf("%s \342\206\224 %s@%s", local, remote, alias);
}

gchar *
clawt_fed_room_banner(
    const gchar *room_id,
    JsonArray   *fleets
){
    g_autofree gchar *alias = NULL;
    JsonObject *fleet = NULL;
    guint i;

    if (!clawt_fed_room_parse(room_id, &alias, NULL, NULL)
        && !clawt_fed_shared_room_parse(room_id, &alias, NULL))
        return NULL;
    for (i = 0; fleets != NULL && i < json_array_get_length(fleets); i++) {
        JsonObject *f = json_array_get_object_element(fleets, i);
        if (f != NULL && g_strcmp0(str(f, "alias"), alias) == 0)
            fleet = f;
    }
    if (fleet == NULL)
        return g_strdup_printf("in the fleet %s, which is no longer linked", alias);
    {
        const gchar *owner = str(fleet, "owner");
        return g_strdup_printf("in %s \302\267 %s%s%s \302\267 %s \302\267 another fleet: "
                               "what you write here leaves this one",
                               str(fleet, "label") != NULL ? str(fleet, "label") : alias,
                               str(fleet, "tier") != NULL ? str(fleet, "tier") : "?",
                               owner != NULL && *owner != '\0' ? " \302\267 " : "",
                               owner != NULL && *owner != '\0' ? owner : "",
                               str(fleet, "health_label") != NULL ? str(fleet, "health_label")
                                                                  : "unknown");
    }
}

gchar *
clawt_fed_shared_room_id(
    const gchar *host,
    const gchar *room
){
    return g_strdup_printf("fedroom:%s:%s", host, room);
}

gboolean
clawt_fed_shared_room_parse(
    const gchar  *room_id,
    gchar       **out_host,
    gchar       **out_room
){
    g_auto(GStrv) parts = NULL;

    if (room_id == NULL || !g_str_has_prefix(room_id, "fedroom:"))
        return FALSE;
    parts = g_strsplit(room_id, ":", -1);
    if (g_strv_length(parts) != 3 || !clawt_is_valid_id(parts[1]) || !clawt_is_valid_id(parts[2]))
        return FALSE;
    if (out_host != NULL)
        *out_host = g_strdup(parts[1]);
    if (out_room != NULL)
        *out_room = g_strdup(parts[2]);
    return TRUE;
}

gchar *
clawt_fed_sparkline(
    JsonArray *values
){
    static const gchar *const bars[] = {
        "\342\226\201", "\342\226\202", "\342\226\203", "\342\226\204",
        "\342\226\205", "\342\226\206", "\342\226\207", "\342\226\210"
    };
    GString *out = g_string_new(NULL);
    gint64 max = 0;
    guint n = values != NULL ? json_array_get_length(values) : 0;
    guint i;

    for (i = 0; i < n; i++)
        max = MAX(max, json_array_get_int_element(values, i));
    for (i = 0; i < n; i++) {
        gint64 v = json_array_get_int_element(values, i);
        guint level = max > 0 ? (guint)((v * 7 + max - 1) / max) : 0;

        g_string_append(out, bars[MIN(level, 7)]);
    }
    return g_string_free(out, FALSE);
}

static JsonArray *
weather_part(
    JsonObject  *fleet,
    const gchar *part
){
    JsonNode *w = fleet != NULL ? json_object_get_member(fleet, "weather") : NULL;
    JsonObject *o = w != NULL && JSON_NODE_HOLDS_OBJECT(w) ? json_node_get_object(w) : NULL;
    JsonNode *a = o != NULL ? json_object_get_member(o, part) : NULL;

    return a != NULL && JSON_NODE_HOLDS_ARRAY(a) ? json_node_get_array(a) : NULL;
}

gchar *
clawt_fed_traffic_spark(
    JsonObject *fleet
){
    JsonArray *volume = weather_part(fleet, "volume");
    g_autoptr(JsonArray) recent = json_array_new();
    guint n = volume != NULL ? json_array_get_length(volume) : 0;
    gint64 total = 0;
    guint i;

    /*
     * The last twenty minutes only, and nothing for a quiet link: a heading
     * shares its line with the fleet's name, and twelve bars of nothing
     * cost the name its room.  The whole hour is in the weather line.
     */
    for (i = n > 4 ? n - 4 : 0; i < n; i++) {
        json_array_add_int_element(recent, json_array_get_int_element(volume, i));
        total += json_array_get_int_element(volume, i);
    }
    if (total == 0)
        return g_strdup("");
    return clawt_fed_sparkline(recent);
}

gchar *
clawt_fed_weather_line(
    JsonObject *fleet
){
    JsonArray *volume = weather_part(fleet, "volume");
    JsonArray *latency = weather_part(fleet, "latency");
    g_autofree gchar *v = clawt_fed_sparkline(volume);
    g_autofree gchar *l = clawt_fed_sparkline(latency);
    gint64 total = 0;
    gint64 last = 0;
    guint i;

    if (volume == NULL && latency == NULL)
        return g_strdup("");
    for (i = 0; volume != NULL && i < json_array_get_length(volume); i++)
        total += json_array_get_int_element(volume, i);
    if (latency != NULL && json_array_get_length(latency) > 0)
        last = json_array_get_int_element(latency, json_array_get_length(latency) - 1);
    return g_strdup_printf("traffic %s %" G_GINT64_FORMAT " in the last hour \302\267 latency %s %"
                           G_GINT64_FORMAT " ms", v, total, l, last);
}

gchar *
clawt_fed_post_text(
    const gchar *room,
    const gchar *id,
    const gchar *from,
    const gchar *body
){
    /* Lengths first, so no field can borrow another's bytes. */
    return g_strdup_printf("clawtilla-room-post/1\n%zu:%s\n%zu:%s\n%zu:%s\n%zu:%s",
                           strlen(room != NULL ? room : ""), room != NULL ? room : "",
                           strlen(id != NULL ? id : ""), id != NULL ? id : "",
                           strlen(from != NULL ? from : ""), from != NULL ? from : "",
                           strlen(body != NULL ? body : ""), body != NULL ? body : "");
}

const gchar *
clawt_fed_delivery_label(
    const gchar *state
){
    static const struct { const gchar *state; const gchar *label; } ticks[] = {
        { "queued",    "\342\227\213 waiting to go" },
        { "sent",      "\342\234\223 sent" },
        { "delivered", "\342\234\223\342\234\223 delivered" },
        { "held",      "\342\217\270 held for their operator" },
        { "declined",  "\342\234\227 declined" },
        { "refused",   "\342\234\227 not delivered" },
        { "expired",   "\342\234\227 gave up" },
    };
    guint i;

    for (i = 0; state != NULL && i < G_N_ELEMENTS(ticks); i++)
        if (g_strcmp0(ticks[i].state, state) == 0)
            return ticks[i].label;
    return NULL;
}

gchar *
clawt_fed_sender_label(
    const gchar *sender
){
    g_autofree gchar *alias = NULL;
    g_autofree gchar *agent = NULL;

    if (sender == NULL)
        return NULL;
    if (clawt_fed_sender_parse(sender, &alias, &agent))
        return g_strdup_printf("%s@%s", agent, alias);
    return g_strdup(sender);
}

/* ---- details and handed work (VENTURE #233) ------------------------------ */

const gchar *
clawt_fed_team_lead(
    JsonObject  *fleet,
    const gchar *team
){
    JsonNode *node = fleet != NULL ? json_object_get_member(fleet, "teams") : NULL;
    JsonArray *teams;
    guint i;

    if (team == NULL || node == NULL || !JSON_NODE_HOLDS_ARRAY(node))
        return NULL;
    teams = json_node_get_array(node);
    for (i = 0; teams != NULL && i < json_array_get_length(teams); i++) {
        JsonNode *item = json_array_get_element(teams, i);
        JsonObject *t = JSON_NODE_HOLDS_OBJECT(item) ? json_node_get_object(item) : NULL;

        if (g_strcmp0(str(t, "id"), team) == 0)
            return str(t, "lead");
    }
    return NULL;
}

gboolean
clawt_fed_agent_is_lead(
    JsonObject *fleet,
    JsonObject *agent
){
    const gchar *lead;

    if (agent == NULL)
        return FALSE;
    if (g_strcmp0(str(agent, "role"), "lead") == 0)
        return TRUE;
    lead = clawt_fed_team_lead(fleet, str(agent, "team"));
    return lead != NULL && g_strcmp0(lead, str(agent, "id")) == 0;
}

/* A team's display name in @fleet, or its id. */
static const gchar *
team_name(
    JsonObject  *fleet,
    const gchar *team
){
    JsonNode *node = fleet != NULL ? json_object_get_member(fleet, "teams") : NULL;
    JsonArray *teams = node != NULL && JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
    guint i;

    for (i = 0; teams != NULL && i < json_array_get_length(teams); i++) {
        JsonNode *item = json_array_get_element(teams, i);
        JsonObject *t = JSON_NODE_HOLDS_OBJECT(item) ? json_node_get_object(item) : NULL;

        if (g_strcmp0(str(t, "id"), team) == 0 && str(t, "name") != NULL)
            return str(t, "name");
    }
    return team;
}

gchar *
clawt_fed_agent_details(
    JsonObject *fleet,
    JsonObject *agent
){
    const gchar *role = str(agent, "role");
    const gchar *team = str(agent, "team");
    const gchar *model = str(agent, "model");
    const gchar *computer = str(agent, "computer");
    const gchar *description = str(agent, "description");
    gboolean lead = clawt_fed_agent_is_lead(fleet, agent);
    GString *out;

    /* Nothing but what every tier sees: no details to show. */
    if (role == NULL && model == NULL && computer == NULL && description == NULL && !lead)
        return NULL;
    out = g_string_new(NULL);

    /* Who it is in its team. */
    if (team != NULL)
        g_string_append_printf(out, "%s of %s", lead ? "Lead" : "Member", team_name(fleet, team));
    else if (lead)
        g_string_append(out, "Lead");

    /* What it runs on. */
    if (model != NULL || computer != NULL) {
        if (out->len > 0)
            g_string_append_c(out, '\n');
        if (model != NULL)
            g_string_append_printf(out, "Model: %s", model);
        if (model != NULL && computer != NULL)
            g_string_append(out, " \xc2\xb7 ");
        if (computer != NULL)
            g_string_append_printf(out, "Computer: %s", computer);
    }

    /* What it is for, in its own words. */
    if (description != NULL) {
        if (out->len > 0)
            g_string_append_c(out, '\n');
        g_string_append(out, description);
    }
    if (out->len == 0) {
        g_string_free(out, TRUE);
        return NULL;
    }
    return g_string_free(out, FALSE);
}

GPtrArray *
clawt_fed_fleet_tasks(
    JsonObject *fleet
){
    GPtrArray *out = g_ptr_array_new();
    JsonNode *node = fleet != NULL ? json_object_get_member(fleet, "tasks") : NULL;
    JsonArray *tasks = node != NULL && JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
    guint i;

    for (i = 0; tasks != NULL && i < json_array_get_length(tasks)
                && out->len < CLAWT_FED_FLEET_TASKS_MAX; i++) {
        JsonNode *item = json_array_get_element(tasks, i);
        JsonObject *t = JSON_NODE_HOLDS_OBJECT(item) ? json_node_get_object(item) : NULL;

        if (str(t, "id") == NULL)
            continue;
        g_ptr_array_add(out, t);
    }
    return out;
}

gchar *
clawt_fed_task_line(
    JsonObject *task
){
    const gchar *title = str(task, "title");
    const gchar *state = str(task, "state");
    const gchar *assignee = str(task, "assignee");

    if (title == NULL || *title == '\0')
        title = str(task, "id");
    return g_strdup_printf("%s \xe2\x80\x94 %s%s%s", title != NULL ? title : "",
                           state != NULL ? state : "unknown",
                           assignee != NULL ? " \xc2\xb7 " : "",
                           assignee != NULL ? assignee : "");
}
