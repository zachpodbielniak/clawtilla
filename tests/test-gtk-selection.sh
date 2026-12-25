#!/usr/bin/env bash
#
# test-gtk-selection.sh - The GTK client acts on what was chosen, not on
# what is chosen by the time the daemon answers
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# This file is part of clawtilla.
#
# The client passes tools/clawt-gtk-selection.sh, and the check itself is
# shown to fail: a check nobody has seen fail is one that says OK.
#
# Hermetic: reads sources, runs nothing.

set -euo pipefail

root="$(CDPATH='' cd "$(dirname "${0}")/.." && pwd)"
work="$(mktemp -d "${TMPDIR:-/tmp}/clawt-gtk-selection-XXXXXX")"
trap 'rm -rf "${work}"' EXIT

# check <name> <pass|fail> <body>: one handler, judged.  ask() waits.
check () {
    local name="${1}"
    local want="${2}"
    local got="pass"

    printf '%s\n' \
        'static JsonNode *' 'ask(ClawtWindow *self)' '{' \
        '    return clawt_window_request(self, "x", NULL);' '}' '' \
        'static void' 'handler(ClawtWindow *self, const gchar *agent)' '{' \
        "${3}" '}' > "${work}/${name}.c"
    bash "${root}/tools/clawt-gtk-selection.sh" "${work}/${name}.c" \
        > "${work}/${name}.log" 2>&1 || got="fail"

    if [[ "${got}" != "${want}" ]]
    then
        echo "gtk-selection test: ${name}: expected ${want}, got ${got}" >&2
        cat "${work}/${name}.log" >&2
        exit 1
    fi
}

check after-a-request fail '    clawt_window_request(self, "x", NULL);
    act(self->selected_agent);'
check after-a-helper fail '    ask(self);
    act(self->selected_session_sid);'
check in-a-branch fail '    if (agent != NULL) {
        ask(self);
    }
    act(self->selected_room);'
check written-after fail '    ask(self);
    self->selected_session_name = g_strdup("x");'
check two-waits fail '    ask(self);
    if (g_strcmp0(self->selected_agent, agent) != 0)
        return;
    ask(self);
    act(self->selected_agent);'
check unexplained fail '    ask(self);
    /* selection-now: */
    act(self->selected_agent);'

# a file on its way and a connection being made wait like any request
for waits in put_attachment get_attachment subscribe connect
do
    check "after-${waits}" fail "    clawt_client_${waits}(self->client, NULL);
    act(self->selected_agent);"
done

# asking whether the place holds is not the same as acting on the answer
check place-asked-only fail '    gboolean here;
    ask(self);
    here = clawt_gtk_place_holds(place, self);
    act(self->selected_agent);
    say(here);'
check place-after-the-branch fail '    ask(self);
    if (clawt_gtk_place_holds(place, self))
        say("here");
    act(self->selected_agent);'
check place-not-left fail '    ask(self);
    if (!clawt_gtk_place_holds(place, self)) {
        say("gone");
    }
    act(self->selected_agent);'
check place-in-the-wrong-arm fail '    ask(self);
    if (!clawt_gtk_place_holds(place, self)) {
        act(self->selected_agent);
        return;
    }'
check place-mixed fail '    ask(self);
    if (agent != NULL && !clawt_gtk_place_holds(place, self))
        return;
    act(self->selected_agent);'
check place-stale fail '    gboolean here;
    ask(self);
    here = clawt_gtk_place_holds(place, self);
    ask(self);
    if (here)
        act(self->selected_agent);'
check files-queued fail '    ask(self);
    send(self->pending);'
check the-menu fail '    ask(self);
    act(self->menu_agent);'

check place-kept pass '    gboolean here;
    ask(self);
    here = clawt_gtk_place_agent_holds(place, self);
    if (here)
        act(self->selected_agent);'
check place-kept-and-left pass '    gboolean here;
    ask(self);
    here = clawt_gtk_place_agent_holds(place, self);
    say("x");
    if (!here)
        return;
    act(self->selected_agent);'
check place-around pass '    ask(self);
    if (reply != NULL && clawt_gtk_place_holds(place, self)) {
        act(self->selected_agent);
        say("here");
    }'
check place-left-in-a-block pass '    ask(self);
    if (reply == NULL || !clawt_gtk_place_holds(place, self)) {
        say("gone");
        return;
    }
    act(self->selected_agent);'
check place-other-arm pass '    ask(self);
    if (!clawt_gtk_place_holds(place, self))
        say("gone");
    else
        act(self->selected_agent);'

check in-the-request pass '    ask_with(clawt_window_request(self, "x", self->selected_agent));'
check compared pass '    ask(self);
    if (g_strcmp0(self->selected_agent, agent) != 0)
        return;
    act(self->selected_agent);'
check place pass '    ask(self);
    if (!clawt_gtk_place_holds(place, self))
        return;
    act(self->selected_agent);'
check left-the-branch pass '    if (agent == NULL) {
        ask(self);
        return;
    }
    act(self->selected_agent);'
check other-arm pass '    if (agent != NULL)
        ask(self);
    else if (self->selected_agent != NULL)
        ask(self);'
check only-words pass '    ask(self);
    /* self->selected_agent is not read */
    say("self->selected_agent");'
check explained pass '    ask(self);
    /* selection-now: the page shows whoever is chosen */
    act(self->selected_agent);'

# a dialog was open for as long as somebody liked
printf '%s\n' 'static void' \
    'on_answered(AdwAlertDialog *dialog, const gchar *answer, gpointer data)' \
    '{' '    ClawtWindow *self = data;' '    act(self->selected_agent);' '}' \
    > "${work}/dialog.c"

if bash "${root}/tools/clawt-gtk-selection.sh" "${work}/dialog.c" \
    > "${work}/dialog.log" 2>&1
then
    echo "gtk-selection test: a dialog's answer may read the selection" >&2
    exit 1
fi

cd "${root}"
bash tools/clawt-gtk-selection.sh

echo "gtk-selection test: OK"
