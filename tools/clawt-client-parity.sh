#!/usr/bin/env bash
#
# clawt-client-parity.sh - The graphical clients (GTK, web and, when it is
# in the tree, libregnum) answer for the same daemon, so they should reach
# the same parts of it.
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# This file is part of clawtilla.
#
# Two clients drifting apart is invisible: nothing breaks, nothing warns,
# and somebody finds out by reaching for the half that was not built.  So
# the rule -- a feature in one exists in the other -- is checked rather
# than remembered, in the same spirit as the stale-config-key and
# undefined-tool checks `make docs-check` already runs.
#
# Two things are compared.
#
# The set of IPC frame kinds each client sends is a proxy for "feature",
# not a definition of one: a client could name a kind and do nothing
# useful with it.  But every real feature has to talk to the daemon to do
# anything, so a kind one client sends and the other never mentions is a
# capability that exists in one place only.
#
# The set of slash commands is compared because the frame-kind check
# missed them entirely -- thirteen of the eighteen were absent from the
# web client and nothing said so, since /files and /agents and /export are
# all built out of frames both clients already sent.  A check that only
# looks at one layer will keep finding nothing at the others.
#
# Two more layers, added after that sentence came true a second time.
# Catppuccin Mocha went into libclawt, which both clients link, and was
# selectable in one of them; the unread marker was built for the GTK
# transcript and not the web one.  Neither sends a frame or answers a
# slash command, so the two checks above reported OK throughout.
#
#   3. **Choice enumerations.**  A `_count()`/`_nth()` family in the
#      public API exists so a client can offer a set of values without
#      naming them.  If either client walks one, both must -- that is
#      exactly the Mocha shape, and it needs nobody to declare anything.
#
#   4. **Hardcoded vocabulary.**  The cause, rather than the symptom: a
#      client naming a value the library enumerates has a copy of the
#      list, and a copy is what drifts.  The values are read out of the
#      library's own table, so a palette added there is checked from the
#      moment it exists.
#
#   5. **Declared affordances.**  Some capabilities are pure interface --
#      the unread marker is a rule and a pill -- and touch no shared
#      symbol at all.  Those are declared here with a marker per client.
#      This layer is honest about its limit: it catches one half being
#      removed or never written, and it cannot catch a feature nobody
#      declared.  Layers 3 and 4 need no declaration; this one does.
#
# What layer 2 cannot see, stated rather than implied: it compares
# `"/name"` *literals*, so a command whose name comes from a skill the
# agent happens to have is invisible to it.  Neither client contains
# those names.  They are declared as affordances instead -- which is
# weaker, and is the honest amount of checking available.

set -euo pipefail

CDPATH=

api_text=""

# CDPATH is cleared above, so a bare cd cannot echo the directory it
# resolved to and have the command substitution capture it as well as pwd's
# own output.
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
#
# The daemon's client surface, which is one file per verb family.
#
# A glob rather than a name, because the dispatch used to be one chain in
# clawt-daemon.c and moving it out left this reading a file with no kinds
# in it at all -- which reported OK for every client, since a client
# cannot be missing a kind that nothing found.
#
DAEMON_SOURCES=("${ROOT}"/src/core/clawt-daemon.c "${ROOT}"/src/core/daemon-*.c)

#
# Kinds a client is allowed to lack, each with the reason.
#
# An entry here is a decision, not a to-do.  Anything without a reason
# somebody would agree with belongs in the client instead.
#
# Read through a nameref in report_missing(), which shellcheck cannot see.
# shellcheck disable=SC2034
declare -A WEB_MAY_LACK=(
    ["call.start"]="a call needs the person's microphone and speaker, and this client has no path to either: calls are taken in GTK and in the terminal; here one that is on is shown, read along and hung up (docs/calls.org, \"In the other clients\")"
    ["call.answer"]="answering is starting a call, and it takes the same microphone; an agent that rings is shown here, with its reason and a way to decline (docs/calls.org, \"When an agent calls you\")"
    ["call.mute"]="the other half of the same: only the client that holds the microphone has one to mute"
    ["config.render"]="reading a rendered libreclaw config is a debugging step; \`clawtilla config render\` is the surface for it"
)

# shellcheck disable=SC2034
declare -A GTK_MAY_LACK=(
    ["agent.file_read"]="same capability, different mechanism: /edit opens the file in \$EDITOR there, which is the better answer when the client and the daemon share a machine"
    ["agent.file_write"]="the other half of the same; \$EDITOR writes the file directly"
    ["browser.list"]="the Browser view's line comes from browser.frame's reply here; the web client reads browser.list for it because its picture is a separate request, and two frames per poll would be two screenshots"
    ["connector.app_call"]="an MCP app's own tools/call comes from its view, and only the web client can draw a view; GTK's Open ... in the browser link opens the web client's page of the same app, where the call is made (docs/connectors.org, \"Apps in chat\")"
    ["office.layout"]="same capability, different process: GTK draws the office through clawtilla-office, whose feed (clients/office/office-feed.c) asks the daemon for the layout itself; the web client has no such process, so its page asks (docs/web-client.org, \"The drawn office\")"
    ["office.world"]="the other half of the same: clawtilla-office's feed reads the world; the web page embeds it"
    ["office.file"]="the same again: clawtilla-office's feed fetches pack files over office.file; the web page inlines the map and tileset it draws"
    ["office.characters"]="the same again: clawtilla-office's feed lists the characters and draws each agent from its sheet; the web page's canvas does it from the scene it carries"
    ["office.character_file"]="the same again: clawtilla-office's feed fetches each sheet and holds it to its sha256; the web page inlines it (checked) or serves it from /office/character/"
)

#
# Where the library keeps a set of values a person chooses between, and
# how to read the values out of it.
#
# Each entry is a file and a sed script that prints one value per line.
# A client is not allowed to contain any of them as a string literal:
# having the list is what makes a client able to disagree with it.
#
# shellcheck disable=SC2034
declare -A VOCABULARIES=(
    ["colour scheme"]="src/config/clawt-appearance.c|s/.*{ *CLAWT_THEME_[A-Z_]*, *\"\([a-z-]*\)\".*/\1/p"
    #
    # CLAWT_MEASURE_DEFAULT is deliberately not in this list. Its nick is
    # "default", which is also a button style in the web client and a
    # dozen other things besides -- so it is evidence of nothing, and a
    # check that reports a hardcoding which is not there is one people
    # learn to ignore. The units that can actually go missing from a
    # client are the three with values.
    #
    ["measure unit"]="src/config/clawt-appearance.c|s/.*{ *CLAWT_MEASURE_\(PERCENT\|COLUMNS\|PIXELS\), *\"\([a-z]*\)\".*/\2/p"
)

#
# Capabilities that are interface and nothing else, with the marker that
# proves each client has one.
#
# A marker is a symbol or a class the feature cannot work without, not a
# label somebody might reword.  Adding a row here is the declaration; the
# check is that both halves answer to it.
#
# shellcheck disable=SC2034
#
# Affordances a client is allowed to lack, keyed "affordance|client",
# each with the reason.  The column for that client in AFFORDANCES is
# then "-", and nothing else may be: an empty or "-" column with no entry
# here is still the failure it always was.  A decision, not a to-do.
#
# shellcheck disable=SC2034
declare -A AFFORDANCE_MAY_LACK=(
    ["Point and Chat bubble|web"]="clawtilla-web is a server: it cannot capture the operator's screen or hold a desktop key, so pointing at something is the desktop clients' (docs/point.org, \"Which clients\"), as Open office is GTK's and lrg's"
    ["Point and Chat mark-up|web"]="the marks are drawn on the Point and Chat picture, which only the desktop clients take (the bubble's own entry above; docs/point.org, \"Marking the picture\")"
    ["remote view eye|web"]="remote view serves tools on the operator's own machine, and clawtilla-web is a server: it has no screen of the person's to offer (docs/remote-view.org, \"Which clients\"), as with Point and Chat"
    ["remote view banner|web"]="the banner marks a lease only a desktop client can hold (the eye's own entry above)"
)

declare -A AFFORDANCES=(
    # A call held in another client (0.108.0, VENTURE #1049): the line that
    # says so, and its way into the session the words are written in.
    ["call that is on"]="clawt_gtk_call_build_others|clawt_web_calls_slot_new|clawt_lrg_calls_draw"
    # An agent that rings (0.110.0, VENTURE #1051): who and why, and a way
    # to decline.  Answering is the desktop client's and the CLI's.
    ["an agent that rings"]="clawt-ring-decline|call-ringing|call.decline"
    ["read a call along"]="clawt-call-read|Read along|clawt_lrg_chat_open_session"
    ["searchable navigation"]="clawt_gtk_build_navigation|navigation-search|navigation_search_changed"
    # App zoom (VENTURE #277).  Web is the browser's own Ctrl +/-/0 and
    # Ctrl+scroll; the marker is a name in the page script, not a handler.
    ["zoom"]="clawt_gtk_bind_zoom|clawt_zoom_native|clawt_lrg_bind_zoom"
    ["named sessions"]="clawt_gtk_fill_session_menu|session_switcher|fill_session_bar"
    # An export or a copy of a conversation holds all of it, read back a
    # page at a time (0.103.0, VENTURE #1014), not the end of it.
    ["whole conversation export"]="clawt_history_pages_next|clawt_history_pages_next|clawt_history_pages_next"
    ["session events"]="clawt_gtk_on_session_event|on_session_fragment|on_session_event"
    ["session last activity"]="session_activity_label|session_activity_label|session_activity_label"
    ["fork from here"]="clawt_gtk_fork_popup|fork_form|on_message_fork"
    #
    # Emoji reactions (0.83.0): chips under a message, drawn from the
    # shared wire form, and a way to add one (layer 1 compares
    # message.react / message.unreact).
    #
    ["reaction chips"]="reactions_bar_new|clawt_web_reactions|reactions_row_new"
    ["reaction picker"]="gtk_emoji_chooser_new|react-picker|add_react_section"
    #
    # `:shortcode:` entry (0.83.0): the `:` completion, on the rule in
    # clawt_emoji_prefix_at(), and a typed :code: turned into its emoji
    # on send.
    #
    ["shortcode completion"]="fill_emoji_list|colon_prefix|emoji_rows_fill"
    ["shortcodes on send"]="clawt_emoji_expand|clawt_emoji_expand|clawt_emoji_expand"
    ["session lineage"]="clawt_session_lineage_label|clawt_session_lineage_label|clawt_session_lineage_label"
    ["best-of rank"]="\"task.rank\"|\"task.rank\"|\"task.rank\""
    ["best-of pick"]="Accept the pick|Accept the pick|Accept the pick"
    #
    # Matrix device verification (VENTURE #476): the inbox draws a
    # verification card with its buttons only, and a Matrix integration
    # offers starting one and bootstrapping cross-signing (layer 1
    # compares the matrix.verify.* kinds).
    #
    ["Matrix verification card"]="\"matrix_verification\"|\"matrix_verification\"|\"matrix_verification\""
    ["Matrix device verification"]="clawt_gtk_matrix_verify_group|clawt_web_matrix_verify_card|clawt_lrg_matrix_verify_clicked"
    # The verification prompt (VENTURE #716): a card's emoji, numbers and
    # answers drawn over whatever page is open, from ClawtVerifyPrompts.
    ["Matrix verification prompt"]="clawt_gtk_verify_prompt_open|clawt_web_verify_prompt_fragment|clawt_lrg_verify_prompt_open"
    ["unread marker"]="unread_marker|unread-rule|unread_rule_new"
    ["live turn steps"]="clawt_gtk_steps_add|turn_steps|steps_add_live"
    ["tool run collapsing"]="clawt_turn_step_run_summary|clawt_turn_step_run_summary|clawt_turn_step_run_summary"
    ["step tone"]="clawt_turn_step_tone|clawt_turn_step_tone|clawt_turn_step_tone"
    ["expand a tool run"]="gtk_expander_set_label_widget|htmx_summary_new_with_text|lrg_expander_new"
    ["steps merged into history"]="clawt_turn_step_precedes|clawt_turn_step_precedes|clawt_turn_step_precedes"
    ["jump to latest"]="jump_revealer|jump-pill|on_jump_clicked"
    ["transcript measure"]="adw_clamp_new|transcript-inner|clawt_measure_resolve_px"
    ["markdown rendering"]="clawt_markdown_to_pango|clawt_markdown_to_html|clawt_lrg_markdown"
    ["attachment previews"]="append_attachment_previews|attachment_element|attachment_previews_append"
    #
    # Files sent with a message: each client puts them with
    # attachment.put and names them in the body with the shared block
    # builder (clawt_attachment_block_*), so every client's message is
    # spelled the one way the previews and the gallery read.
    #
    ["send a file with a message"]="body_with_attachments|clawt_attachment_block_add|clawt_lrg_body_with_attachments"
    #
    # A conversation's files as a grid (since 0.52.0): every client asks
    # attachment.list (layer 1 compares the kind) and draws tiles from
    # it; and each draws a PDF's first page and a text file's first lines
    # from attachment.thumbnail, an image from its own bytes.
    #
    ["conversation files"]="clawt_gtk_show_conversation_files|clawt_web_files_grid|clawt_lrg_gallery_rows"
    ["file thumbnails"]="gallery_preview|/thumb?size=|on_gallery_thumbnail"
    #
    # Why? on a task's diff (VENTURE #149): a line of the Changes view
    # asks provenance.why (layer 1 compares the kind), and the chain is
    # drawn hop by hop with links to the task, the room and the agent.
    #
    ["why on a diff line"]="on_diff_clicked|diff-why|on_diff_why"
    ["why hop links"]="on_why_link|why_hop_links|on_why_link_clicked"
    #
    # Rehearsals (VENTURE #148): the page's kinds are compared by layer
    # 1; these are the four Rehearse actions, each a rehearsal.start with
    # a different source, and the held calls drawn apart from the rest.
    #
    ["rehearse a routine"]="on_routine_rehearse|/routines/%s/rehearse|clawt_lrg_rehearse(editor->app, \"routine_id\""
    ["rehearse a trigger"]="on_trigger_rehearse|/triggers/%s/rehearse|clawt_lrg_rehearse(editor->app, \"trigger_id\""
    ["rehearse a task"]="on_task_rehearse|/tasks/%s/rehearse|clawt_lrg_rehearse(tasks.app, \"task_id\""
    ["rehearse an agent"]="clawt_gtk_open_rehearse_form|clawt_web_rehearse_card|clawt_lrg_rehearse_form"
    ["rehearsal held calls"]="highlight_held|rehearsal-held|clawt_lrg_rehearsal_line_is_held"
    ["unread count"]="clawt-unread-badge|unread-badge|unread-badge"
    ["unread tab total"]="adw_view_stack_page_set_badge_number|unread_total|clawt_lrg_unread_badge"
    ["message runs"]="clawt_chat_run_is_start|clawt_chat_run_is_start|clawt_chat_run_is_start"
    ["transcript stamps"]="clawt_chat_time_label|clawt_chat_time_label|clawt_chat_time_label"
    ["day dividers"]="day_divider|day-divider|day_divider_new"
    ["sender avatars"]="adw_avatar_new|msg-avatar|sender_avatar"
    #
    # Generated faces (since 0.53.0; docs/agents.org, "Generated faces"):
    # every client draws the shared geometry, takes the daemon's resolved
    # face from agent.list, turns the eyes toward the pointer over an
    # agent, offers the picker with Shuffle in New agent and on the agent
    # page, and stops the motion when the reader asks.
    #
    ["generated face"]="clawt_gtk_face_new|clawt_face_svg|clawt_lrg_face_new"
    ["face from the daemon"]="clawt_gtk_face_note|clawt_web_face_note|clawt_lrg_face_note"
    ["eyes follow the pointer"]="clawt_gtk_face_track|'pointermove'|clawt_lrg_face_track"
    ["face picker"]="clawt_gtk_face_picker_new|clawt_web_face_picker|clawt_lrg_face_picker_new"
    ["face shuffle"]="clawt_gtk_face_picker_shuffle|face-shuffle|clawt_lrg_face_picker_shuffle"
    ["still faces"]="clawt_gtk_faces_set_animate|clawt_faces|clawt_lrg_faces_set_animate"
    ["own-turn bubbles"]="clawt-bubble|msg-self|own_bubble_new"
    ["alerts surface"]="build_alerts_panel|alert-row|build_alerts_panel"
    #
    # The notification list is the daemon's (docs/clients.org,
    # "Notifications"): which events are alerts, their tier and their
    # words are decided once, in libclawt, by the daemon -- so the rows
    # that used to check each client classified and worded the stream the
    # same way are gone, and these check that each client draws the one
    # list: its bell from the same sum, the four sections, a menu on
    # every row.  The notice.* kinds themselves are layer 1's.
    #
    ["bell from the daemon's list"]="clawt_notice_list_badge|clawt_notice_list_badge|clawt_notice_list_badge"
    ["unread rule"]="clawt_unread_should_count|clawt_unread_should_count|clawt_unread_should_count"
    #
    # Unread held by the daemon (docs/clients.org, "Unread"): each client
    # takes the daemon's counts from room.list, places "New messages"
    # from the read mark, and offers Mark as read in the agent list's
    # menu with libclawt's words.  room.read itself is layer 1's.
    #
    ["unread from the daemon"]="clawt_unread_seed|clawt_unread_seed|clawt_lrg_unread_seed"
    ["new messages from the read mark"]="clawt_unread_rule_index|clawt_unread_rule_index|clawt_unread_rule_index"
    ["agent list mark as read"]="clawt_agent_menu_read_label|clawt_agent_menu_read_label|clawt_agent_menu_read_label"
    # Mute notifications / Unmute in the same menu, in libclawt's words;
    # notice.mute itself is layer 1's.  A muted agent's pill stays,
    # dimmed, and leaves every total through the one rule.
    ["agent list mute"]="clawt_agent_menu_mute_label|clawt_agent_menu_mute_label|clawt_agent_menu_mute_label"
    ["muted agents out of every total"]="clawt_unread_total|clawt_unread_total|clawt_unread_total"
    ["agent list mark all as read"]="mark-all-read|clawt_web_mark_all_read_button|clawt_lrg_mark_all_read"
    ["team tally"]="clawt_team_tally|clawt_team_tally|clawt_team_tally"
    ["fleet warnings"]="append_warning_rows|clawt_web_warnings|append_warning_rows"
    ["peer conversations"]="fill_conversation_menu|conversation_switcher|conversation_picker"
    ["team busy marker"]="clawt-team-busy|clawt-team-busy|clawt-team-busy"
    #
    # The roster's waiting mark (#198 #306): an agent between turns with
    # a wait pending or a task open is drawn with animated dots, on its
    # row and on its team's heading.  Quoted, so the shared helpers'
    # own "clawt-waiting-dots" class cannot stand in for a row that
    # stopped asking for the mark.
    #
    ["sidebar waiting mark"]="\"clawt-waiting\"|\"clawt-waiting\"|\"clawt-waiting\""
    ["team waiting marker"]="\"clawt-team-waiting\"|\"clawt-team-waiting\"|\"clawt-team-waiting\""
    ["team tags on the heading"]="clawt-team-tags|clawt-team-tags|clawt-team-tags"
    ["follow the live edge"]="clawt_transcript_is_at_bottom|transcript-end|clawt_transcript_is_at_bottom"
    ["notification sections"]="append_chats|clawt_web_notices_sections|append_chats"
    ["agent attachments"]="fetch_attachment|attachment_element|fetch_agent_attachment"
    ["fleet activity ages"]="clawt_activity_elapsed_label|clawt_activity_elapsed_label|clawt_activity_elapsed_label"
    ["stop is agent-wide"]="clawt_activity_stop_prompt|clawt_activity_stop_prompt|clawt_activity_stop_prompt"
    ["steer only where it reaches"]="\"steerable\"|\"steerable\"|\"steerable\""
    ["flow groups by sender"]="flow_run_sender|flow_run_sender|flow_run_sender"
    ["notification row menus"]="popup_notice_menu|notice-row|\"notice.grok-remove\""
    ["composer on the message column"]="CHAT_BODY_INSET|chat-gutter|CHAT_BODY_INSET"
    ["reading measurements"]="build_reading_group|clawt_run_gap|build_reading_card"
    ["measure units"]="clawt_measure_unit_count|clawt_measure_unit_count|clawt_measure_unit_count"
    ["computer types"]="clawt_computer_type_count|clawt_computer_type_count|clawt_computer_type_count"
    ["import modes"]="clawt_import_mode_count|clawt_import_mode_count|clawt_import_mode_count"
    ["palettes from disk"]="clawt_appearance_scheme_count|clawt_appearance_scheme_count|clawt_appearance_scheme_count"
    ["message boundary in a run"]="CHAT_MESSAGE_SPACING|msg-time|CHAT_MESSAGE_SPACING"
    ["decision inbox"]="build_decision_page|decision-row|decision-card"
    #
    # The count on the top-level tab, which is a different thing from
    # the page: the GTK client sums a section's pages onto its own tab
    # and the web client draws a pill on Work.  Neither touches a shared
    # symbol, so layers 3 and 4 cannot see it -- and the web half did
    # not exist until the daemon started saying when a decision was
    # settled, without which a count could only ever go up.
    #
    ["decision count on a tab"]="clawt_gtk_set_page_badge|clawt_web_app_open_decisions|CLAWT_PAGE_DECISIONS, open"
    ["connection reachability"]="clawt_connection_probe|clawt_connection_probe|clawt_connection_probe"
    ["identity size"]="clawt-identity-size|clawt-identity-size|clawt-identity-size"
    ["connection banner"]="connection_banner|clawt-connection-banner|clawt_lrg_update_banner"
    ["daemon version check"]="note_daemon_version|note_daemon_version|note_daemon_version"
    ["connection notice"]="clawt_connection_notice_text|clawt_connection_notice_text|clawt_connection_notice_text"
    ["start on a remote daemon"]="opt_profile|opt_profile|opt_profile"
    #
    # The daemon a desktop client chose from last-connection and could
    # not use (since 0.52.0): a toast when the profile is gone, and Use
    # Local beside Connections… while it has never answered, both drawn
    # from clawt_connection_offer_local().  The web client has no
    # last-connection file -- it serves the daemon its command line
    # names -- so its marker is the named decision that it never passes
    # "remembered", not a button it would have nothing to draw for.
    #
    ["remembered daemon fallback"]="clawt_connection_offer_local|WEB_REMEMBERS_NO_CONNECTION|clawt_connection_offer_local"
    ["resync after a gap"]="\"resync\"|\"resync\"|\"resync\""
    ["stop the running turn"]="on_stop_turn|stop_turn_button|on_stop_turn_clicked"
    ["decision options stack"]="decision_option_button|decision-options|decision_option_button"
    #
    # A decision drawn inline in the room it was asked from, as a second
    # view of the inbox's record: the card, its placement between the
    # messages by the shared rule, the sentence saying how it ended, and
    # a press that tells the daemon it came from the chat.  A client
    # missing any of the four draws a question the others place, settle
    # or attribute differently.
    #
    ["inline decision in chat"]="clawt_gtk_inline_decision_append|clawt_web_decision_inline|inline_card_append"
    # What an approval masks, on an explicit action, in the inbox and in
    # the conversation (decision.reveal).
    ["reveal what is masked"]="clawt_decision_object_can_reveal|clawt_decision_object_can_reveal|clawt_decision_object_can_reveal"
    ["reveal what is masked, inline"]="clawt_decision_can_reveal|clawt_decision_can_reveal|clawt_decision_can_reveal"
    ["inline decision placement"]="clawt_decision_precedes|clawt_decision_precedes|clawt_decision_precedes"
    ["inline decision outcome"]="clawt_decision_outcome_text|clawt_decision_outcome_text|clawt_decision_outcome_text"
    ["inline press says where"]="CLAWT_DECISION_VIA_CHAT|CLAWT_DECISION_VIA_CHAT|CLAWT_DECISION_VIA_CHAT"
    ["inline view follows settling"]="clawt_decision_apply_event|sse:fleet|clawt_lrg_inline_decision_event"
    ["sidebar face"]="clawt_gtk_build_avatar|agent-face|clawt_lrg_avatar(app, agent->name"
    #
    # The fleet sidebar folds away.  GTK's split view and its toggle;
    # the web client's drawer at phone width (its desktop layout has no
    # collapse, by decision -- docs/web-client.org); the lrg toggle,
    # which is a drawer below CLAWT_LRG_NARROW_WIDTH.  GTK and lrg save
    # the choice as sidebar_collapsed; the web client has none to save.
    #
    ["sidebar collapses"]="clawt_appearance_set_sidebar_collapsed|nav-toggle|clawt_lrg_window_toggle_sidebar"
    #
    # The operator's own tasks (since 0.36.0): writing one down, for an
    # agent or for the backlog; assigning one off the backlog; and a
    # task's page -- its thread, its history and a box to comment in.
    #
    ["new task"]="on_new_task_create|/tasks/new|on_new_task_response"
    ["assign from the backlog"]="on_assign_confirm|/tasks/%s/assign|on_assign_response"
    ["task thread and comment"]="on_comment_send|/tasks/%s/comment|on_comment_response"
    ["fleet export and import"]="clawt_gtk_build_pack_page|/settings/pack/import|clawt_lrg_settings_pack_page"
    ["history page"]="clawt_gtk_build_history_page|/settings/history/%s/restore|clawt_lrg_settings_history_page"
    ["skill tests"]="on_tests_clicked|/skills/%s/tests/run|on_tests_clicked"
    ["projects page"]="clawt_gtk_build_projects_page|/settings/projects/add|clawt_lrg_settings_projects_page"
    ["task changes"]="on_show_changes|/tasks/%s/changes|on_changes_clicked"
    ["remove a checkout"]="on_remove_checkout|/tasks/%s/checkout_remove|on_remove_checkout_clicked"
    ["review a result"]="on_review_verdict|/tasks/%s/review|on_review_clicked"
    ["task waits for"]="on_unlink|/tasks/%s/unlink|on_unlink_clicked"
    ["task history"]="\"journal\", \"true\"|clawt_web_payload_set_bool(payload, \"journal\", TRUE)|\"journal\", \"true\""
    #
    # Per-agent computer settings that apply to some computer types only.
    # Each client draws the row from the agent member the daemon reports
    # for exactly those types, so the member name is the marker: a client
    # that stopped reading it would offer the setting everywhere or
    # nowhere.  The limits are marked by each key a client saves: the
    # swap key, the one that has to be ordered against memory on a save,
    # and the process and memory limits beside it.  The closing quote is
    # part of the memory marker, so `memory_swap` cannot satisfy it.
    #
    ["computer start choice"]="\"computer_start\"|\"computer_start\"|\"computer_start\""
    ["container limits"]="\"computer.container.memory_swap\"|\"computer.container.memory_swap\"|\"computer.container.memory_swap\""
    ["container process limit"]="\"computer.container.pids_limit\"|\"computer.container.pids_limit\"|\"computer.container.pids_limit\""
    ["container memory limit"]="\"computer.container.memory\"|\"computer.container.memory\"|\"computer.container.memory\""
    ["ssh wake command"]="\"ssh_wake_command\"|\"ssh_wake_command\"|\"ssh_wake_command\""
    #
    # The agent view's "Waiting for" list. The frames (wait.list,
    # wait.cancel) are layer 1's; this is the schedule line, which every
    # client must draw from the one library function rather than its own
    # wording of "next check in".
    #
    ["waiting for schedule"]="clawt_wait_schedule_label|clawt_wait_schedule_label|clawt_wait_schedule_label"
    #
    # The Fleet page: what each agent costs and which sit idle, the last
    # fourteen days, and stopping the idle ones -- one at a time and all
    # at once.  The text is libclawt's in all three.
    #
    ["fleet cost by agent"]="clawt_usage_fleet_row_subtitle|clawt_usage_fleet_row_subtitle|clawt_usage_fleet_row_subtitle"
    ["fleet days strip"]="clawt_usage_fleet_strip|clawt_usage_fleet_strip|clawt_usage_fleet_strip"
    ["stop an idle agent"]="on_fleet_stop|/fleet-usage/%s/stop|on_stop_clicked"
    ["stop the idle ones"]="on_stop_idle_confirmed|/fleet-usage/stop-idle|on_stop_idle_confirmed"
    #
    # The plan allowances above the spend (usage.providers): a meter per
    # window coloured by its level, the reset in words, and a re-read.
    # Each client calls the library for all three, so a client that drew
    # the windows and forgot the meter or the reset is caught here.
    #
    ["allowance meter level"]="clawt_usage_window_level|clawt_usage_window_level|clawt_usage_window_level"
    ["allowance reset label"]="clawt_usage_window_reset_label|clawt_usage_window_reset_label|clawt_usage_window_reset_label"
    ["allowance login status"]="clawt_usage_login_status_label|clawt_usage_login_status_label|clawt_usage_login_status_label"
    ["allowance read again"]="on_limits_refresh|/f/fleet-limits?ask=1|request_limits(user_data, TRUE)"
    #
    # Ephemeral helpers and team tags (0.55.0): the HELPER badge and its
    # tooltip from the library, Reap in the inspector (agent.reap, not
    # agent.remove, so the word matches what happens), and the team
    # editor's Tags field, filled from the library's join.
    #
    ["helper badge"]="clawt_ephemeral_badge_for|clawt_ephemeral_badge_for|clawt_ephemeral_badge_for"
    ["reap a helper"]="on_reap_agent|/a/%s/reap|on_reap_confirmed"
    ["team tags field"]="clawt_team_tags_label|clawt_team_tags_label|clawt_team_tags_label"
    # federation (0.66.0): the Federation settings page
    ["federation peer line"]="clawt_fed_peer_summary|clawt_fed_peer_summary|clawt_fed_peer_summary"
    ["federation health dot"]="clawt-fed-health|fed-health|clawt-fed-health"
    ["federation tier badge"]="clawt-fed-tier|fed-tier|clawt-fed-tier"
    ["federation invite"]="clawt-fed-invite|fed-invite|clawt-fed-invite"
    ["federation accept preview"]="federation.invite.inspect|federation.invite.inspect|federation.invite.accept"
    ["federation grant editor"]="clawt-fed-grant-editor|fed-grant-editor|clawt-fed-grant-editor"
    ["federation activity"]="clawt_fed_audit_line|clawt_fed_audit_line|clawt_fed_audit_line"
    # federation (0.67.0): other fleets in the sidebar
    ["linked fleet sections"]="clawt-fed-section|fed-section|clawt-fed-section"
    ["linked fleet chips"]="clawt_fed_filter_chips|clawt_fed_filter_chips|clawt_fed_filter_chips"
    ["linked fleet filter"]="clawt_fed_filter_matches|clawt_fed_filter_matches|clawt_fed_filter_matches"
    ["remote agent presence"]="clawt_fed_agent_presence|clawt_fed_agent_presence|clawt_fed_agent_presence"
    # federation (0.68.0): writing to another fleet's agent
    ["open remote conversation"]="on_fed_agent_pressed|on_fleet_open|on_fed_agent_clicked"
    ["remote chat banner"]="clawt_fed_room_banner|clawt_fed_room_banner|clawt_fed_room_banner"
    # federation (0.71.0)
    ["fleet weather"]="clawt_fed_traffic_spark|clawt_fed_traffic_spark|clawt_fed_traffic_spark"
    # federation (0.72.0)
    ["federation rules editor"]="clawt-fed-rule|fed-rule|clawt-fed-rule"
    ["office.peers deprecation notice"]="clawt-fed-deprecated|fed-deprecated|clawt-fed-deprecated"
    # federation (0.73.0)
    ["message delivery ticks"]="clawt-fed-delivery|fed-delivery|clawt-fed-delivery"
    ["config change notes"]="clawt_gtk_append_change_note|change_note_element|append_change_note(app"
    #
    # The Office page (0.56.0): the roster line from the library, and the
    # slot the drawn office goes in -- a note in a build without OFFICE=1.
    #
    ["office roster"]="clawt_office_roster_line|clawt_office_roster_line|clawt_office_roster_line"
    #
    # Point and Chat (VENTURE #427, docs/point.org): the bubble and the
    # settings group on Appearance.  Not in the web client, by decision
    # (AFFORDANCE_MAY_LACK above).
    #
    ["Point and Chat bubble"]="clawt_gtk_point_open|-|clawt_lrg_point_open"
    # The ring on the picture moved, and the user's own marks drawn on it,
    # in an editor opened from the bubble.
    ["Point and Chat mark-up"]="clawt_gtk_point_markup_open|-|clawt_lrg_point_markup_open"
    #
    # Remote view (VENTURE #433, docs/remote-view.org): the eye beside the
    # composer that offers the conversation's agent this screen, and the
    # banner in the tone's colour while it is on.
    #
    ["remote view eye"]="clawt_gtk_view_build_controls|-|build_view_controls"
    ["remote view banner"]="clawt_gtk_view_build_banner|-|build_view_banner"
    ["office drawn"]="clawt_gtk_office_view_attach|clawt_web_office_view_add|clawt_lrg_office_view_add"
    ["office on and world"]="on_enabled_changed|/office/set|on_toggle"
    ["office custodial team"]="on_install_custodians|/office/custodians|on_install_custodians"
    ["open on the office"]="opt_office|opt_office|open_office"
    #
    # The Spending page's ledger: the grouping is a library enumeration,
    # so layer 3 already sees the selector -- but the unpriced-turn
    # sentence and the CSV export are each one call, sent no frame of
    # their own (usage.ledger is shared) and spell out nothing.  The
    # export is a save dialog in GTK and lrg and a download in the web
    # client; each writes libclawt's document, so the marker is that.
    #
    ["spending notes (unpriced turns, paid media)"]="clawt_usage_ledger_notes|clawt_usage_ledger_notes|clawt_usage_ledger_notes"
    ["spending csv export"]="clawt_usage_ledger_csv(root)|clawt_usage_ledger_csv(root)|clawt_usage_ledger_csv(root)"
    #
    # The ledger's Group by control itself.  Layer 3 sees a client walk
    # clawt_usage_group_*, which a client could do for a column heading
    # and still offer no way to choose; the control is each client's own.
    #
    ["spending group by"]="on_spending_group_changed|spending_tabs(\"Group by\"|clawt_lrg_form_add(form, \"Group by\""
    #
    # The Spend page (docs/spending.org, "The Spend page"): every client
    # draws clawt_usage_chart_model() and decides nothing of its own.
    # The period and view lists are clawt_usage_chart_period_* and
    # clawt_usage_chart_view_*, compared by layer 3 without a row here.
    #
    ["spend chart model"]="clawt_usage_chart_model|clawt_usage_chart_model|clawt_usage_chart_model"
    ["acknowledged answers"]="clawt_message_ack_label|clawt_message_ack_label|clawt_message_ack_label"
    # A teammate's answer handed back to the conversation that asked
    # (answer_from), and what a turn that asked ended with (waiting_on).
    ["an answer handed back"]="clawt_message_answer_label|clawt_message_answer_label|clawt_message_answer_label"
    ["waiting on a teammate"]="clawt_message_waiting_note|clawt_message_waiting_note|clawt_message_waiting_note"
    ["merged deliveries as sections"]="clawt_merge_split|clawt_merge_split|clawt_merge_split"
    #
    # Delegation modes: a consultation's question and answer are marked
    # in the chat, a consulted task carries the badge, a task delegated
    # with `thread: new` shows its own room and opens it, and a decision
    # raised inside delegated work says who it was put to first.  The
    # wording is libclawt's in all three; the room is opened by each
    # client's own control, so that marker is the handler.
    #
    ["consultation in the chat"]="clawt_message_consult_label|clawt_message_consult_label|clawt_message_consult_label"
    ["consultation task badge"]="clawt_task_consult_label|clawt_task_consult_label|clawt_task_consult_label"
    ["a task's own room"]="clawt_task_thread_summary|clawt_task_thread_summary|clawt_task_thread_summary"
    ["open a task's own room"]="on_task_open_room|htmx_a_new_with_href(url)|on_open_room_clicked"
    ["decision routed to"]="clawt_decision_routed_label|clawt_decision_routed_label|clawt_decision_routed_label"
    ["decision routed to, inline"]="clawt_decision_routed_text|clawt_decision_routed_text|clawt_decision_routed_text"
    #
    # A turn a restart or a stop cut short, drawn as the daemon's notice
    # with libclawt's label in all three; and an agent's rebuild request,
    # drawn as a decision that says what it destroys (the `loses` member)
    # beside Approve and Decline.
    #
    ["interrupted-turn notices"]="clawt_message_interrupted_label|clawt_message_interrupted_label|clawt_message_interrupted_label"
    #
    # Steering (agents.steer): a message handed to the turn already
    # running is drawn as steered, not as one waiting for a turn, with
    # libclawt's label; and the steer level is explained in the agent's
    # settings in libclawt's words, so the three say what the daemon does.
    #
    ["steered messages"]="clawt_message_steered_label|clawt_message_steered_label|clawt_message_steered_label"
    ["explain an agent's steer level"]="clawt_steer_policy_explanation|clawt_steer_policy_explanation|clawt_steer_policy_explanation"
    # What a draft a Stop hook refused does to the reply
    # (model.refused_drafts), and why it does nothing on another CLI.
    ["drafts a Stop hook refused"]="clawt_refused_drafts_notice|clawt_refused_drafts_notice|clawt_refused_drafts_notice"
    #
    # Cross-talk summaries (orchestration.crosstalk_summary): the
    # daemon's note of an agent-to-agent exchange is drawn as one, with
    # libclawt's badge and a "View in Flow" action per exchange that
    # opens the conversation on the Flow page; and the per-agent setting
    # is titled and explained in libclawt's words in every client.
    #
    ["cross-talk summary badge"]="clawt_crosstalk_mark_label|clawt_crosstalk_mark_label|clawt_crosstalk_mark_label"
    ["cross-talk summary opens Flow"]="clawt_crosstalk_flow_label|clawt_crosstalk_flow_label|clawt_crosstalk_flow_label"
    ["tell me about agent-to-agent conversations"]="clawt_crosstalk_summary_explanation|clawt_crosstalk_summary_explanation|clawt_crosstalk_summary_explanation"
    # Where those summaries go (crosstalk_summary_to): back to the Matrix
    # room or group the request came from, or always the chat.
    ["where cross-talk summaries go"]="clawt_crosstalk_summary_to_explanation|clawt_crosstalk_summary_to_explanation|clawt_crosstalk_summary_to_explanation"
    #
    # A generic ACP agent (model.provider: acp): the command that is the
    # agent, named and explained in libclawt's words in all three.
    #
    ["an acp agent's command"]="clawt_model_catalog_acp_command_hint|clawt_model_catalog_acp_command_hint|clawt_model_catalog_acp_command_hint"
    ["rebuild requests say what is lost"]="\"loses\"|\"loses\"|\"loses\""
    ["rebuild requests are badged"]="clawt_gtk_badge(\"rebuild\"|clawt_web_badge(\"rebuild\"|clawt_lrg_badge(\"rebuild\""
    # ...and say it once: the question is drawn without the loss
    # paragraph each client draws on its own.
    ["rebuild question without its loss"]="clawt_decision_question_text|clawt_decision_question_text|clawt_decision_question_text"
    ["ack-check model choices"]="clawt_ack_check_model_nth_value|clawt_ack_check_model_nth_value|clawt_ack_check_model_nth_value"
    #
    # Rounds in a group room and the budget per task tree: a divider
    # where each round starts and the note under a withheld mention,
    # both worded by libclawt; the two settings on the Orchestration
    # page (the budget through orchestration.set, each room's cap
    # through room.set, neither a frame of its own).  The alert naming an
    # exhausted tree is the daemon's notification list's now, worded by
    # clawt_alert_text_for_event().
    #
    ["round dividers"]="clawt_round_label|clawt_round_label|clawt_round_label"
    ["withheld mentions say why"]="clawt_round_skip_note|clawt_round_skip_note|clawt_round_skip_note"
    ["tree budget setting"]="\"tree_message_budget\"|\"tree_message_budget\"|\"tree_message_budget\""
    ["thread cap per room"]="\"max_chain\"|\"max_chain\"|\"max_chain\""
    #
    # The Grok page: the bots and who may reach them, handing one a job on
    # an agent's behalf, the jobs in libclawt's tones, the routine prompt
    # and the MCP key, both in one step (VENTURE #349) -- and the badge,
    # counted by the daemon in all three.
    #
    ["grok bots"]="gtk_list_box_append(self->grok_bot_list, bot_row|bot_element(json_array_get_object_element|bot_row(app, json_array_get_object_element"
    ["grok send a job"]="\"grok.send\"|\"grok.send\"|\"grok.send\""
    ["grok jobs"]="clawt_grok_job_state_tone|clawt_grok_job_state_tone|clawt_grok_job_state_tone"
    ["grok routine prompt"]="\"grok.routine_prompt\"|\"grok.routine_prompt\"|\"grok.routine_prompt\""
    ["grok mcp key"]="\"grok.mcp_key\"|\"grok.mcp_key\"|\"grok.mcp_key\""
    ["grok one-step setup"]="\"grok.setup\"|\"grok.setup\"|\"grok.setup\""
    ["grok cancel or remove a job"]="\"grok.remove\"|\"grok.remove\"|\"grok.remove\""
    ["grok remove asks first"]="clawt_grok_job_remove_question|clawt_grok_job_remove_question|clawt_grok_job_remove_question"
    ["grok count on a tab"]="clawt_gtk_refresh_grok_badge|clawt_web_app_grok_attention|REFRESH_GROK"
    ["browser view"]="clawt_gtk_build_browser_view|/f/a/:id/browser|build_browser_view"
    ["click in the browser"]="on_picture_pressed|/browser/click|on_browser_click"
    ["open a page in the browser"]="\"browser.open\"|/browser/open|\"browser.open\""
    ["choose the secrets an agent may have filled"]="on_grant_toggled|/browser/secret|on_browser_grant"
    ["list the vault entries by name"]="clawt_vault_entry_label|clawt_vault_entry_label|clawt_vault_entry_label"
    #
    # When and where a secret was last filled.  The line is part of
    # libclawt's session line (clawt_browser_session_line() appends
    # clawt_browser_fill_line()), so the session line is the marker: a
    # client that wrote its own would lose the fill.
    #
    ["vault last fill on the browser line"]="clawt_browser_session_line|clawt_browser_session_line|clawt_browser_session_line"
    #
    # Servers with many tools, on the Connectors page: each connector's
    # tool count and whether agents see it as a directory (libclawt's
    # sentence in all three), and the per-connector Auto / Always / Never
    # choice.  The choice walks clawt_tool_directory_mode_*, which layer 3
    # already compares; this row is the control it lives in.  The
    # thresholds are connector.settings, layer 1's.
    #
    ["connector tool count"]="clawt_mcp_directory_status_label|clawt_mcp_directory_status_label|clawt_mcp_directory_status_label"
    ["present as a directory"]="build_directory_choice|directory_form|directory_choice"
    #
    # The result budget (docs/connectors.org, "Results bigger than the
    # budget"): each connector's own field, the fleet's beside the
    # directory thresholds, and the notice a trimmed result leaves in the
    # transcript -- one library predicate, so all three recognise it the
    # same way.
    #
    ["connector result budget"]="build_budget_field|clawt_web_budget_form|budget_field"
    ["fleet result budget"]="settings_max_result_bytes|clawt_web_fleet_budget|fleet_budget_field"
    ["trimmed result notice"]="clawt_mcp_result_is_notice|clawt_mcp_result_is_notice|clawt_mcp_result_is_notice"
    #
    # MCP apps in chat (docs/connectors.org, "Apps in chat").  Recorded as
    # affordances, not an exception, by decision: the web client draws the
    # app in its sandboxed frame; GTK and lrg have no HTML engine and link
    # to the web client's view of the same app.  All three ask
    # connector.app_get, which layer 1 compares.
    #
    ["show apps in chat"]="build_apps_switch|clawt_web_apps_form|apps_toggle"
    ["MCP app in chat"]="app_link_button|clawt_web_app_frame|app_link"
    # An app calling its own server's tools (connector.app_call): the
    # web client's bridge makes the call; GTK and lrg reach it through the
    # same link to the web client's page of the app (layer 1's exception
    # map says so for the frame kind).
    ["MCP app calls its own tools"]="app_link_button|data-app-call|app_link"
    #
    # A group room drawn beside the agents, and the two things you can
    # only do to one from a client.
    #
    # None of this is visible to the other layers: a room row sends no
    # frame of its own -- it opens with the same room.history every
    # agent chat uses -- and "the composer works here" is the absence of
    # a rule rather than a call.  Layer 5 is the only one that can see
    # that a client draws rooms at all.
    #
    ["rooms in the sidebar"]="room_row|room_row|room_row"
    ["making a room"]="clawt_gtk_on_new_room|on_new_room_submit|on_room_response"
    # The wording is libclawt's (clawt_room_sidebar_subtitle()), so the
    # marker is the call: a client spelling its own line had "1 members"
    # and promised answers in a "Problems to look at" room.
    ["a room says how it delivers"]="clawt_room_sidebar_subtitle|clawt_room_sidebar_subtitle|clawt_room_sidebar_subtitle"
    #
    # Putting a room in a team's group.
    #
    # The web route for this existed and nothing on the page posted to
    # it, so a GTK operator could drag a room onto a heading and a web
    # operator could not do it at all -- and layer 1 saw `room.set` in
    # both clients, because GTK sends it for a rename too.  A dead route
    # is exactly what layer 5 is for.
    #
    ["moving a room to a team"]="move_room_to_team|team_picker_for(\"r\"|\"room.set\""
    ["picture editor"]="build_avatar_group|on_avatar_set|build_avatar_group"
    #
    # A description under each agent's name, and the setting that keeps
    # it for the pointer instead.
    #
    # The GTK sidebar has drawn this as a row subtitle since it was
    # written and the web sidebar drew nothing at all -- for as long,
    # and reported by nothing, because a subtitle sends no frame,
    # answers no command and spells out no library value.  Layer 5 is
    # the only one that can see it, which is exactly what layer 5 is
    # for.
    #
    ["agent descriptions"]="clawt-agent-row|agent-desc|clawt-agent-row"
    ["hide agent descriptions"]="build_fleet_list_group|clawt_agent_desc|build_agent_list_card"
    #
    # Which standing is drawn beside a name.  The rule itself is in the
    # library, so layer 3 would catch a client that stopped walking it
    # -- but neither client walked it for a year while `team_role` sat
    # unread in every `agent.list` reply, so the *drawing* is declared
    # too.
    #
    ["team standing badges"]="CLAWT_TEAM_BADGE_LEAD|CLAWT_TEAM_BADGE_LEAD|CLAWT_TEAM_BADGE_LEAD"
    #
    # Clicking a face to see the picture properly.
    #
    # Neither half shares a symbol with the other -- one opens a
    # GtkWindow, the other toggles an overlay from the page-head script
    # -- so layers 1 to 4 are all blind to it.
    #
    ["enlarge a profile picture"]="on_avatar_preview_clicked|avatar-zoom|avatar_preview_open"
    ["trigger secret shown once"]="secret_shown_once|secret_shown_once|secret_shown_once"
    ["trigger verification capture"]="on_trigger_capture|on_trigger_capture|on_trigger_capture"
    #
    # A trigger's delivery mode, pending cap and payload filter.  The mode
    # list is walked from the library (layer 3) and trigger.match_test is
    # a frame (layer 1), but neither sees the controls themselves: a
    # client could send `max_pending` from nowhere, or walk the modes into
    # a help text and offer no selector.  So each control is declared.
    #
    ["trigger delivery mode"]="on_mode_changed|add_mode_field|clawt_lrg_trigger_mode_hints"
    ["trigger pending cap"]="pending_row|add_pending_field|editor->pending"
    ["trigger payload filter"]="match_row_add|add_match_editor|match_line_add"
    ["filter path from a delivery"]="on_match_field_picked|htmx_datalist_new_with_id|on_field_picked"
    ["composer drafts"]="clawt_gtk_persist_draft|draft_key_for|chat_persist_draft"
    ["steer a busy agent"]="\"steered\"|\"steered\"|\"steered\""
    #
    # What an agent is doing, as opposed to whether its process is up.
    #
    # Both clients call the same library function, so the marker is that
    # call in each -- layer 3 does not see it because the rule is a
    # helper rather than a _count()/_nth() enumeration, and layer 4 does
    # not because neither client spells any of its output out.
    #
    ["agent activity"]="clawt_agent_activity_label|clawt_agent_activity_label|clawt_agent_activity_label"
    #
    # A routine that can never fire says why.
    #
    # The daemon has answered this as `problem` since routine.list was
    # written and only the web client drew it -- and the GTK row was not
    # merely silent, it drew "only when you ask", which is what it draws
    # for a `manual` routine.  Layers 1 to 4 are all blind to it: the
    # frame kind is shared, no command names it, it is not an
    # enumeration, and neither client spells the message out.
    #
    # Matched on each client's own rendering rather than on the member
    # name, because `"problem"` is also how an integration binding
    # reports its own trouble in three other files.
    #
    ["a broken routine says why"]="will never run|routine, \"problem\"|will never run"
    #
    # routines.max_start_failures: the limit in the editor with libclawt's
    # explanation, a routine turned off for it saying why, and the one
    # click that turns it back on; the alert is the daemon's notification
    # list's (clawt_alert_text_for_event()).  The frame is routine.update
    # in every client -- which each already sends for Save -- and the
    # wording is a library call, so layers 1 to 4 see none of it.
    #
    ["routine start-failure limit"]="clawt_routine_start_failures_hint|clawt_routine_start_failures_hint|clawt_routine_start_failures_hint"
    ["a routine turned off says why"]="clawt_routine_turned_off_note|clawt_routine_turned_off_note|clawt_routine_turned_off_note"
    ["turn a routine back on"]="on_routine_turn_on|/routines/%s/enable|on_routine_turn_on"
    #
    # An update the daemon found.
    #
    # Both clients read it out of control.status and hand it to the same
    # library sentence, so the marker is the field each keeps it in.
    # Layer 1 cannot see it -- control.status is a frame both already
    # send, and this is a member inside its reply.
    #
    ["an available update"]="daemon_update|daemon_update|daemon_update"
    #
    # Holding the fleet, and saying which agents are held.
    #
    # The frame kinds are caught by layer 1 -- both clients send
    # control.pause and control.resume as literals -- but the *badge*
    # that says an agent is held is not a frame, so it is declared.
    #
    ["a held agent is drawn as held"]="clawt_hold_label|clawt_hold_label|clawt_hold_label"
    #
    # Sandboxing an agent's own tools (runtime.confine).
    #
    # The key is in the schema, so a generated form shows it whether or
    # not anybody declared it -- which is exactly why it is declared: the
    # setting is only usable with the library's label and sentence on it,
    # and with the warning that says the agent is a shadow because
    # bubblewrap is missing.  Neither is a frame, an enumeration walk or a
    # vocabulary, so layers 1 to 4 cannot see a client that dropped them.
    #
    ["sandbox an agent's own tools"]="clawt_agent_confine_label|clawt_agent_confine_label|clawt_agent_confine_label"
    ["why a sandboxed agent cannot start"]="clawt_agent_confine_notice|clawt_agent_confine_notice|clawt_agent_confine_notice"
    # Confining an agent's own tools to its computer (VENTURE #431): the
    # switch in Computer settings, the daemon's reason it cannot be turned
    # on, the reset that applies it, and the badge on a confined agent.
    ["confine an agent's own tools to its computer"]="clawt_agent_confine_tools_label|clawt_agent_confine_tools_label|clawt_agent_confine_tools_label"
    ["why confined tools cannot be turned on"]="\"confine_tools_refusal\"|\"confine_tools_refusal\"|\"confine_tools_refusal\""
    ["reset after confining an agent's tools"]="clawt_agent_confine_tools_reset_note|clawt_agent_confine_tools_reset_note|clawt_agent_confine_tools_reset_note"
    ["confined badge"]="clawt_agent_confine_tools_badge|clawt_agent_confine_tools_badge|clawt_agent_confine_tools_badge"
    #
    # The egress gate (runtime.network, egress.allow).
    #
    # The network choice is a schema enum, so layers 1 to 4 see a form
    # field whether or not a client named its choices -- which is the
    # part that makes it usable: "Through clawtilla's gate" rather than
    # "gated", and the reason it is greyed while the sandbox is off.
    # The agent view's "egress: gated (N refused today)", its refusal
    # lines and its brokered-key rows are reply members, not frames.
    # The allowlist's frames are layer 1's; its label and sentence are
    # declared here so all three say the same thing about it.
    #
    ["name an agent's network choices"]="clawt_egress_network_choice_label|clawt_egress_network_choice_label|clawt_egress_network_choice_label"
    ["why the network cannot be gated"]="clawt_egress_network_notice|clawt_egress_network_notice|clawt_egress_network_notice"
    ["an agent's egress summary"]="clawt_egress_status_line|clawt_egress_status_line|clawt_egress_status_line"
    ["an agent's egress refusals"]="clawt_egress_refusal_line|clawt_egress_refusal_line|clawt_egress_refusal_line"
    ["which keys the broker holds"]="\"brokered\"|\"brokered\"|\"brokered\""
    ["the fleet's egress allowlist"]="clawt_egress_allowlist_label|clawt_egress_allowlist_label|clawt_egress_allowlist_label"
    #
    # Integration forms drawn from the shared field table.
    #
    # Not a frame kind and not an enumeration -- both clients send
    # integration.update either way -- so layers 1 to 4 are blind to it,
    # and the web client spent a long time rendering three of the eight
    # types as "this type declares no settings of its own" while GTK had
    # full editors for them.
    #
    ["integration fields"]="clawt_integration_fields|clawt_integration_fields|clawt_integration_fields"
    # A credential field is asked for as a reference and never shown
    # back -- an apprise notifier's URL is one, and so is every token.
    ["integration secret field as a reference"]="CLAWT_FIELD_SECRET|CLAWT_FIELD_SECRET|CLAWT_FIELD_SECRET"
    #
    # A skill's `/name` is dynamic, so layer 2 cannot see it.
    #
    # That layer compares `"/name"` string literals, which is exactly
    # right for the built-in commands and useless here: these come from
    # whatever skills the selected agent has been assigned, and neither
    # client contains their names at all.  Declared here instead, with
    # the limitation stated rather than left for somebody to discover
    # when the check reports OK through a client that lost the feature
    # entirely.
    #
    ["skill commands in the composer"]="clawt_gtk_skill_commands|slash-popover|skill_commands_cached"
    # The `@` completion. Both markers name the thing that offers the
    # names, not the matcher: clawt_mention_prefix_at() is in the
    # library and both clients would match it, so a client that lost
    # its completion entirely would still report OK.
    ["mention completion"]="fill_mention_list|mention-popover|mention_rows_fill"
    # Arrowing through a completion list and taking one with Return or
    # Tab. A separate affordance from the list itself, because a client
    # can perfectly well draw the names and offer no way to reach them
    # without the mouse -- which is what both did until it was added.
    ["completion keyboard navigation"]="completion_move|cmp_move|completion_move"
    # Slash commands answered in a room. Both clients run the fleet-wide
    # ones there and refuse the agent-scoped ones with the same
    # sentence; the web one used to post them into the room as messages
    # instead, so `/help` arrived as a message reading "/help".
    # The marker is a fragment both sources hold on one line: the GTK
    # sentence is split across two string literals, so a longer phrase
    # matches in the web client and nowhere in the other.
    ["commands in a room"]="about one agent|about one agent|about one agent"
    # Return sends and Shift+Return is a newline. The web composer is a
    # textarea, which does not submit its form on Return the way a
    # single-line input does, so this had to be written rather than
    # inherited -- until it was, the only way to send from that client
    # was the mouse, and Shift+Return did the same thing as Return.
    ["enter sends, shift+enter newlines"]="GDK_SHIFT_MASK|shiftKey|LRG_INPUT_MODIFIER_SHIFT"
    ["skill command expansion"]="clawt_gtk_skill_expand|skill.expand|\"skill.expand\""
    ["skills library"]="clawt_gtk_refresh_skills|clawt_web_skills_body|refresh_skills_library"
    ["skill provenance"]="Provenance|sha256|Provenance"
    ["skill scan warnings"]="Not copied|Not copied|Not copied"
    #
    # Skills agents propose (clawtilla_skill_propose).  The frames are
    # layer 1's (skill.proposals, skill.proposal_resolve); these are the
    # three things a person needs that no frame proves: the decision card
    # recognising a proposal by the library's own rule, the card showing
    # the proposed text (or the diff) with Approve / Reject / Edit, and
    # the Skills page listing what is pending, who proposed it and why.
    #
    ["skill proposal decisions"]="clawt_skill_proposal_id_is_valid|clawt_skill_proposal_id_is_valid|clawt_skill_proposal_id_is_valid"
    ["skill proposal review"]="clawt_gtk_proposal_review|web_proposal_review|lrg_proposal_review"
    ["pending skill proposals"]="append_pending_proposals|web_pending_proposals|lrg_pending_proposals"
    ["fleet recall"]="recall_entry|recall-form|recall_entry"
    ["recall results"]="refresh_recall_once|recall-hit|recall-hit"
    ["operator profile"]="operator_view|operator-profile|operator-profile"
    ["screen preview"]="screen_picture|screen-frame|screen_picture"
    ["screen takeover"]="on_screen_take|on_screen_take|on_screen_take"
    ["screen input"]="on_screen_input|on_screen_input|on_screen_input"
    ["stale frame label"]="\"stale\"|\"stale\"|\"stale\""
    ["vnc viewer"]="clawt_vnc_viewer_launch|viewer.vv|clawt_vnc_viewer_launch"
    ["teach recordings"]="teach_group|add_teach_section|teach_group"
    #
    # The caveat, which is the one part of this feature that must not be
    # in only one client.
    #
    # A recording of a demonstration is credential material until
    # somebody has read it, and the sentence saying so is carried on the
    # trace precisely so that every surface shows it. A client that drew
    # the recordings and not the caveat would be the one somebody used
    # to decide a trace was safe to share.
    #
    ["teach caveats"]="caveats|caveats|caveats"
    #
    # Per-device tokens.  The four device.* kinds are compared by layer 1;
    # these are the halves that send nothing of their own.  Pairing with
    # a code goes through the library on the *connecting* side, inside
    # ClawtClient's handshake, so no client spells `device.redeem` and
    # layer 1 is blind to whether a connection screen offers it at all.
    # The countdown and the last-seen phrasing are libclawt's, so the
    # marker is the call in each.
    #
    ["pair with a code"]="clawt_connection_new_paired|/settings/connections/pair|clawt_connection_pair(job->connection"
    # Memory review: the journal's words for an action's reversal are the
    # library's, so a row's button reads the same in all three.
    # The sentinel's Issues: the report's age and each kind's name are the
    # library's words, so a stale report reads as stale in all three.
    ["issues report age"]="clawt_sentinel_age_text|clawt_sentinel_age_text|clawt_sentinel_age_text"
    ["issue kind label"]="clawt_sentinel_kind_label|clawt_sentinel_kind_label|clawt_sentinel_kind_label"
    # First-reply rescue: the offer's sentence and each switch's label are
    # the library's, so no client claims more than the daemon can see.
    ["first-reply rescue offer"]="clawt_rescue_offer_text|clawt_rescue_offer_text|clawt_rescue_offer_text"
    ["first-reply switch label"]="clawt_rescue_switch_label|clawt_rescue_switch_label|clawt_rescue_switch_label"
    ["memory review undo"]="clawt_memory_journal_undo_label|clawt_memory_journal_undo_label|clawt_memory_journal_undo_label"
    # The periodic memory review (memories.review.model): the proposals
    # list with Accept and Reject sends memory.proposal_* (layer 1), but
    # the fleet's model choice is a walk of the ack-check catalogue that
    # another page already makes, so layer 3 cannot tell whether this
    # card offers it.  The group is the marker.
    # Saved steps under the Screen view (docs/computers.org, "Saved
    # steps"): the section itself, and the per-list switch between
    # "picture and title" and "title only", whose words are the daemon's
    # (check_line, other_check_label) so no client spells a check.
    ["saved steps"]="clawt_gtk_build_saved_steps|clawt_web_add_saved_steps|clawt_lrg_steps_build"
    ["saved steps check"]="\"steps.set_check\"|/steps/check|\"steps.set_check\""
    ["memory review proposals"]="clawt_gtk_build_memory_proposals|clawt_web_add_memory_proposals_card|build_memory_proposals"
    ["memory review model"]="\"memory.review_set\"|\"memory.review_set\"|\"memory.review_set\""
    ["pairing countdown"]="clawt_device_countdown_text|clawt_device_countdown_text|clawt_device_countdown_text"
    ["device last seen"]="clawt_device_seen_text|clawt_device_seen_text|clawt_device_seen_text"
    # Revoke is the owner's; a paired device signs itself out.  Each
    # client asks the library which button a row gets.
    ["revoke or sign out per row"]="clawt_device_row_action|clawt_device_row_action|clawt_device_row_action"
    ["a code on screen learns it was used"]="\"device.paired\"|/settings/devices/pair-status|\"device.paired\""
    # The pairing link `device.pair` returns, drawn as a QR code for a
    # phone to scan (or shown as text in a build without libqrencode).
    # It arrives in a reply every client already requests, so layer 1
    # cannot see whether a dialog draws it; the marker is each client's
    # call into the library's encoder.
    ["pairing QR code"]="clawt_gtk_qr_texture|clawt_qr_render_svg|clawt_qr_encode"
    #
    # model.fallbacks: the ordered editor and the badge on an agent
    # running on one.  The alert that says why, in the daemon's own
    # sentence, is the notification list's (clawt_alert_text_for_event()).
    # A list editable in one client and a three-field text box in another
    # is the drift this table exists for; so is an agent marked as away in
    # one sidebar and not the next.
    #
    ["fallback list editor"]="fallback_editor_draw|clawt_web_fallback_card|draw_fallbacks"
    ["on fallback badge"]="clawt_gtk_failover_badge|clawt_web_failover_badge|clawt_lrg_badge(agent->fallback"
    # The same badge on the Fleet page, from usage.summary's `failover`.
    ["on fallback badge on the Fleet page"]="fleet_fallback|fleet_fallback|fleet_fallback"
    #
    # Connector sign-in and several accounts: a remote server added by its
    # URL alone (the name proposed from the host), a Sign in that names
    # where it happens when discovery found a server or the server refused
    # the agent, and the account label on every connector row -- the one
    # thing that tells two accounts on one service apart.  Each is the
    # library's own function, so the marker is the rule, not its wording.
    #
    ["connector added by URL"]="clawt_connector_name_for_url|clawt_connector_name_for_url|clawt_connector_name_for_url"
    ["connector sign in at its server"]="clawt_connector_sign_in_label|clawt_connector_sign_in_label|clawt_connector_sign_in_label"
    ["account label on connector rows"]="clawt_connector_row_subtitle|clawt_connector_row_subtitle|clawt_connector_row_subtitle"
    ["account label asked for a second account"]="required for a second account|required for a second account|unique, for a second account"
    #
    # The integration broker's row on the Connectors page: its state in
    # the library's word for it, the gateway's dashboard (where SaaS
    # sign-ins happen), and start, stop and restart.  Layer 1 sees the
    # four broker.* frames; it cannot see that a client draws the state
    # or offers the dashboard, which send nothing of their own.
    #
    ["broker state on connectors"]="clawt_broker_state_label|clawt_broker_state_label|clawt_broker_state_label"
    ["broker dashboard"]="clawt_broker_status_open_url|clawt_broker_status_open_url|clawt_broker_status_open_url"
    #
    # Tailscale Serve for the dashboard (0.80.0): the switch is the
    # broker.serve frame, which layer 1 sees; the sentence saying where it
    # is served, or why not, sends nothing of its own.
    #
    ["broker serve caption"]="clawt_broker_serve_caption|clawt_broker_serve_caption|clawt_broker_serve_caption"
    #
    # Each team's "Problems to look at" room has a sidebar row.  It sends
    # no frame of its own -- it is room.list read with a different
    # filter -- so layer 1 cannot see a client that lists only declared
    # rooms, and the incidents would then be readable nowhere but the
    # Tasks page.  The marker is the library predicate every listing
    # site calls.
    #
    ["incidents rooms in the sidebar"]="clawt_room_is_listed|clawt_room_is_listed|clawt_room_is_listed"
    #
    # The Tasks page's "Problems to look at" section, its Retry on each
    # open incident, and Retry on a failed task row.  task.retry and
    # incident.list are layer 1's; the section, and which rows offer the
    # button, are not -- a failed row is offered Retry by the library's
    # rule, so the button and the daemon's refusal cannot disagree.
    #
    ["problems to look at section"]="\"Problems to look at\"|\"Problems to look at\"|\"Problems to look at\""
    ["retry an incident"]="retry_button(self, \"incident\"|/incidents/%s/retry|retry_button(\"incident\""
    ["a task whose agent is missing"]="missing_note|missing_note|missing_note"
    ["retry a failed task"]="clawt_task_json_retryable|clawt_task_json_retryable|clawt_task_json_retryable"
    #
    # Another agent's long request folds to one line in a peer
    # conversation, opens in place with "Show less", and "View exchange"
    # lists that peer's requests and this agent's answers.  No frame of
    # its own -- the exchange is room.history read through a library
    # filter -- so layer 1 cannot see a client that skipped it.  The
    # markers are the library rule, its label and the filter, each of
    # which the feature cannot work without.
    #
    ["fold long peer requests"]="clawt_chat_should_fold|clawt_chat_should_fold|clawt_chat_should_fold"
    ["show less on a folded request"]="clawt_chat_fold_show_less_label|clawt_chat_fold_show_less_label|clawt_chat_fold_show_less_label"
    ["view a peer exchange"]="clawt_chat_exchange(|clawt_chat_exchange(|clawt_chat_exchange("
    #
    # An open-room link -- `clawtilla-gtk --open`, `/r/<room>`,
    # `clawtilla-lrg --open` -- checked against the rooms that exist.
    #
    ["open-room links"]="clawt_open_target_resolve|clawt_open_target_resolve|clawt_lrg_open_resolve"
)

usage () {
    cat <<'USAGE'
clawt-client-parity.sh - check the graphical clients cover the same daemon

Usage:
  clawt-client-parity.sh [--list] [--help]

  --list    print each client's coverage instead of only the differences
  --help    this text

Exits non-zero when the clients (gtk, web, and lrg when clients/lrg
exists) differ at any of five layers:

  1. an IPC frame kind one sends and another never mentions
  2. a slash command the GTK composer answers and another does not
  3. a library choice enumeration one walks and another does not
     (clawt_lrg_* families are clawtilla-lrg's alone)
  4. a value from a library vocabulary that any client spells out
  5. a declared interface affordance missing from any of them

Layers 1-4 need nothing declared.  Layer 5 does, and cannot catch a
feature nobody declared -- it is there for the capabilities that are pure
interface and touch no shared symbol at all.

An exception map in this script records the deliberate differences.  An
entry there is a decision, not a to-do.

Examples:
  # As part of the build
  make parity

  # See what each client actually reaches
  tools/clawt-client-parity.sh --list
USAGE
}

#
# Every frame kind the daemon answers.
#
# Taken from the daemon rather than from a list here, so a kind added
# there is compared from the moment it exists.
#
# Comments removed first, for the same reason the client sources are read
# that way: this file is full of prose quoting the code it describes, and
# a kind named only in a paragraph is a kind the daemon does not answer.
#
daemon_kinds () {
    strip_comments "${DAEMON_SOURCES[@]}" \
        | grep -o 'kind, "[a-z_.]*"' \
        | sed 's/kind, "//; s/"//' \
        | sort -u
}

#
# The frame kinds a client's code -- comments already removed -- mentions.
#
# Intersected with the daemon's own list, because a client is full of
# dotted strings that are not frame kinds -- css classes, file names,
# member names.
#
# It takes the stripped corpus rather than a directory because it used to
# take a directory and grep the sources raw, while layers 3 to 5 all went
# through strip_comments().  That is the rule this script states twice
# and applied in three of five places, and the failure it produces is the
# one already written down here: a comment explaining that something was
# *removed* still contains its name, so the check reads the removed thing
# as present and reports OK.  Nothing was being masked when this was
# fixed -- every kind and command in a client comment was also in that
# client's code -- which is exactly how long a latent one waits.
#
client_kinds () {
    if [[ $# -ne 1 ]]
    then
        # shellcheck disable=SC2016
        echo '`client_kinds()` requires 1 positional argument' >&2
        echo 'client_kinds <stripped-source-file>' >&2
        exit 1
    fi

    comm -12 \
        <(grep -o '"[a-z_]\+\.[a-z_.]\+"' "${1}" \
            | tr -d '"' | sort -u) \
        <(daemon_kinds)
}

#
# The slash commands a client answers.
#
# Both keep them in a table of "/name" literals, which is enough to
# compare without either having to declare anything for this script's
# benefit.  Read from the stripped corpus, for the reason above: the GTK
# client's own comments name commands, and a comment is not an answer.
#
client_commands () {
    if [[ $# -ne 1 ]]
    then
        # shellcheck disable=SC2016
        echo '`client_commands()` requires 1 positional argument' >&2
        echo 'client_commands <stripped-source-file>' >&2
        exit 1
    fi

    #
    # A client with no slash commands at all is an empty set, not a
    # failure -- and under `set -o pipefail` grep's "no matches" exit
    # would otherwise take the whole script down before it printed
    # anything, which is a parity check that reports nothing and exits 1.
    # Exit 1 is "found none"; exit 2 is a real error and still counts.
    #
    { grep -ohE '"/[a-z][a-z-]*"' "${1}" || [[ $? -eq 1 ]]; } \
        | tr -d '"' \
        | sort -u
}

#
# The public headers with the comments taken out.
#
# For the same reason the client sources are read that way, one layer
# down -- and it came true here too.  clawt_page_count()'s own doc
# comment explains that there is deliberately no clawt_page_nth() beside
# it, and naming the function it does not have was enough to make this
# read the pair as present: the family was then reported as walked by
# one client and not the other, which is a real failure mode being
# announced about an API that does not exist.
#
# Built once, in main(), beside every other temporary file this script
# makes -- and *not* here, which is where it used to be.
#
# It was created lazily inside a `public_api()` that every caller invoked
# as `api="$(public_api)"`.  A command substitution is a subshell, so the
# assignment never reached the parent: the memoisation it was written for
# never once took effect, and -- worse -- the EXIT trap below saw an
# empty `api_text` and removed nothing.  Each run left two 330KB copies
# of every public header in /tmp, and 202 of them had accumulated before
# anybody counted.  The comment ten lines up about locals and the EXIT
# trap is the same hazard, spotted for the other eleven files and missed
# for this one.
#

#
# The choice enumerations the public API offers.
#
# A `_count()` with a matching `_nth()` is the library saying "here is a
# set, walk it".  Read from the headers rather than listed here, so one
# added later is compared from the moment it exists.
#
enumerations () {
    local api
    local family

    api="${api_text}"

    for family in $(grep -ohE '\bclawt_[a-z0-9_]+_count[[:space:]]*\(' \
                        "${api}" \
                    | tr -d ' (' | sed 's/_count$//' | sort -u)
    do
        #
        # Only the ones that are a *set of choices*.  clawt_memory_store_count()
        # and clawt_room_get_message_count() are counts of things that
        # happened, and have no _nth() beside them precisely because
        # there is nothing to offer.
        #
        if grep -qhE "\b${family}_nth[[:space:]]*\(" "${api}"
        then
            echo "${family}"
        fi
    done
}

#
# Whether a client walks a given enumeration.
#
# Takes the client's comment-stripped code rather than its directory,
# for the third time in this file and the same reason each time: prose
# that *names* a function is not a call to it.  The topbar's comment
# says it is "walked out of clawt_section_count()", and with the raw
# sources that sentence alone was enough to report the enumeration as
# walked -- deleting the loop under it changed nothing.
#
# The two other layers already read stripped code; this one did not, so
# the rule was about those call sites rather than about the check.
#
walks_enumeration () {
    if [[ $# -ne 2 ]]
    then
        # shellcheck disable=SC2016
        echo '`walks_enumeration()` requires 2 positional arguments' >&2
        echo 'walks_enumeration <code-file> <family>' >&2
        exit 1
    fi

    grep -qE "\b${2}_(count|nth)[[:space:]]*\(" "${1}"
}

#
# A client's sources with the comments taken out.
#
# Layers 4 and 5 look for a literal, and this file is full of prose that
# quotes the very things they look for -- the comment explaining why the
# stylesheet spells `data-theme="light"` contains "light", and the one
# explaining the fallback contains "system".  Grepping the prose reported
# two hardcodings that were not there and would have taught somebody to
# ignore the check.
#
# Written to a file and grepped, never piped into `grep -q`.  Under
# `set -o pipefail` that pipeline reports *failure on success*: grep
# exits the moment it matches, awk dies of SIGPIPE with 141, and the
# pipeline takes the worst status -- so every marker that was present
# reported missing.  It is also read once per client rather than once
# per value.
#
# Only `/*  */`, because that is the only comment form the codebase uses.
# A `/*` inside a string literal would end the visible text early; there
# are none, and the failure mode is a missed hit rather than a false one.
#
strip_comments () {
    awk '
    {
        line = $0
        out = ""

        while (length(line) > 0) {
            if (incomment) {
                p = index(line, "*/")
                if (p == 0) { line = "" }
                else { incomment = 0; line = substr(line, p + 2) }
            } else {
                p = index(line, "/*")
                if (p == 0) { out = out line; line = "" }
                else {
                    out = out substr(line, 1, p - 1)
                    incomment = 1
                    line = substr(line, p + 2)
                }
            }
        }

        print out
    }' "$@"
}

#
# Every line of a client's own code, comments removed.
#
client_code () {
    if [[ $# -ne 1 ]]
    then
        # shellcheck disable=SC2016
        echo '`client_code()` requires 1 positional argument' >&2
        exit 1
    fi

    strip_comments "${1}"/*.c
}

#
# The same, minus the stylesheet.
#
# A CSS rule is not a capability.  A class the sheet styles and nothing
# renders is dead CSS -- and it satisfied the affordance check on its own,
# because the marker for a drawn thing is usually the class name and the
# class name is in both files.  Eight of the declared markers were in
# web-style.c as well as in a renderer, so deleting the renderer half of
# any of them reported OK: the exact shape of gap this check exists to
# catch, in the check.
#
# Layers 1 to 4 keep the whole corpus.  A stylesheet can genuinely reach a
# frame kind (it cannot) and can genuinely hardcode a library vocabulary
# value (it does, in each client's own dialect, on purpose) -- so the
# narrowing is for layer 5 alone, which is the layer about things being
# *drawn*.
#
client_render_code () {
    if [[ $# -ne 1 ]]
    then
        # shellcheck disable=SC2016
        echo '`client_render_code()` requires 1 positional argument' >&2
        exit 1
    fi

    local files=()
    local file

    for file in "${1}"/*.c
    do
        #
        # clawtilla-lrg's stylesheet is its theme document: the style
        # classes it paints are no more a capability than a CSS rule is.
        #
        [[ "${file}" == *-style.c ]] && continue
        [[ "${file}" == */lrg-theme-model.c ]] && continue
        files+=("${file}")
    done

    strip_comments "${files[@]}"
}

#
# Every value a library vocabulary holds.
#
vocabulary_values () {
    if [[ $# -ne 1 ]]
    then
        # shellcheck disable=SC2016
        echo '`vocabulary_values()` requires 1 positional argument' >&2
        exit 1
    fi

    local spec="${1}"
    local file="${spec%%|*}"
    local script="${spec#*|}"

    sed -n "${script}" "${ROOT}/${file}" | sort -u
}

report_missing () {
    if [[ $# -ne 4 ]]
    then
        # shellcheck disable=SC2016
        echo '`report_missing()` requires 4 positional arguments' >&2
        echo 'report_missing <label> <other> <missing-file> <exception-map>' >&2
        exit 1
    fi

    local label="${1}"
    local other="${2}"
    local missing_file="${3}"
    local -n exceptions="${4}"
    local failures=0
    local kind

    while read -r kind
    do
        [[ -z "${kind}" ]] && continue

        if [[ -v exceptions["${kind}"] ]]
        then
            printf '  %-28s allowed: %s\n' \
                "${kind}" "${exceptions[${kind}]}"
            continue
        fi

        printf '  %-28s in %s, missing from %s\n' \
            "${kind}" "${other}" "${label}"
        failures=$((failures + 1))
    done < "${missing_file}"

    return "${failures}"
}

#
# Choice enumerations the web client is allowed not to walk, each with
# the reason.  Same rule as the maps above: a decision, not a to-do.
# GTK and clawtilla-lrg are still compared with each other for these.
#
# shellcheck disable=SC2034
declare -A WEB_MAY_NOT_WALK=(
    ["clawt_point_setting"]="Point and Chat's settings (point.yaml) describe the screen of the machine a client runs on; clawtilla-web is a server, which cannot see the operator's screen, so it has no Point and Chat to configure (docs/point.org, \"Which clients\")"
    ["clawt_point_markup_color"]="the colours of the marks drawn on a Point and Chat picture; clawtilla-web has no Point and Chat (it cannot capture the operator's screen), so it has no picture to mark up (docs/point.org, \"Which clients\")"
    ["clawt_window_buttons"]="minimize, maximize and close belong to a desktop window; the web client's window is the browser's, and it draws none to hide"
)

#
# Kinds clawtilla-lrg is allowed to lack, each with the reason.  Same rule
# as the two maps above: a decision, not a to-do.
#
# shellcheck disable=SC2034
declare -A LRG_MAY_LACK=(
    ["call.start"]="a call needs the person's microphone and speaker, and this client has no path to either: calls are taken in GTK and in the terminal; here one that is on is shown, read along and hung up (docs/calls.org, \"In the other clients\")"
    ["call.answer"]="answering is starting a call, and it takes the same microphone; an agent that rings is shown here, with its reason and a way to decline (docs/calls.org, \"When an agent calls you\")"
    ["call.mute"]="the other half of the same: only the client that holds the microphone has one to mute"
    ["agent.file_read"]="same capability as GTK's, same mechanism: the file opens in \$EDITOR, which is the better answer when the client and the daemon share a machine"
    ["agent.file_write"]="the other half of the same; \$EDITOR writes the file directly"
    ["browser.list"]="the Browser view's line comes from browser.frame's reply here, as in GTK; the web client reads browser.list because its picture is a separate request"
    ["connector.app_call"]="as in GTK: an app's own call comes from its view, which only the web client draws; lrg links to the web client's page of the app, where the call is made"
    ["office.layout"]="as in GTK: lrg draws the office in an OFFICE=1 build with the scene and feed it shares with clawtilla-office (clients/office/), and the feed asks for the layout; the web client's canvas is its own renderer, so its page asks"
    ["office.world"]="the other half of the same: the shared feed reads the world; the web page embeds it"
    ["office.file"]="the same again: the shared feed fetches pack files over office.file; the web page inlines the map and tileset it draws"
    ["office.characters"]="as in GTK: the shared feed lists the characters and the shared scene draws them; the web page's canvas does it from the scene it carries"
    ["office.character_file"]="as in GTK: the shared feed fetches each sheet and holds it to its sha256; the web page inlines it (checked) or serves it from /office/character/"
)

#
# The clients, in the order they are reported, and where each lives.
#
# A table rather than a pair because there are three now, and the old
# script's shape -- `gtk` and `web` variables, `comm` between exactly two
# sets, a marker split on one `|` -- had the number two built into every
# line.  clawtilla-lrg is optional and its directory may not exist in a
# tree that never built it, so it is compared only when it is there.
#
CLIENT_NAMES=(gtk web)
declare -A CLIENT_DIRS=(
    [gtk]="${ROOT}/clients/gtk"
    [web]="${ROOT}/clients/web"
    [lrg]="${ROOT}/clients/lrg"
)

if [[ -d "${CLIENT_DIRS[lrg]}" ]]
then
    CLIENT_NAMES+=(lrg)
fi

# Per-client temporary files, filled in main().
#
# new_tmp() stores the name in the variable it is given rather than
# printing it.  `x="$(new_tmp)"` would run it in a subshell, recording the
# file in a TMPFILES the EXIT trap never sees -- the leak this script's
# api_text once had, 202 copies of the public headers deep.
declare -A KINDS_FILE=()
declare -A CODE_FILE=()
declare -A RENDER_FILE=()
declare -A CMDS_FILE=()
TMPFILES=()

cleanup () {
    if [[ ${#TMPFILES[@]} -gt 0 ]]
    then
        rm -f "${TMPFILES[@]}"
    fi
}

trap cleanup EXIT

new_tmp () {
    local file

    file="$(mktemp)"
    TMPFILES+=("${file}")
    printf -v "${1}" '%s' "${file}"
}

# The index of a client in CLIENT_NAMES, which is its column in a marker.
client_column () {
    local i

    for i in "${!CLIENT_NAMES[@]}"
    do
        [[ "${CLIENT_NAMES[${i}]}" == "${1}" ]] && { echo "${i}"; return; }
    done

    echo -1
}

main () {
    local list=0
    local client
    local tmp

    while [[ $# -gt 0 ]]
    do
        case "${1}" in
            --list) list=1 ;;
            -h|--help) usage; exit 0 ;;
            *) echo "clawt-client-parity: unknown option ${1}" >&2
               usage >&2
               exit 2 ;;
        esac
        shift
    done

    #
    # Not locals: the EXIT trap fires after main() has returned, and a
    # local is gone by then -- which under `set -u` turns a clean run into
    # "unbound variable" printed after the result.
    #
    new_tmp tmp; api_text="${tmp}"

    for client in "${CLIENT_NAMES[@]}"
    do
        new_tmp tmp; CODE_FILE[${client}]="${tmp}"
        new_tmp tmp; RENDER_FILE[${client}]="${tmp}"
        new_tmp tmp; KINDS_FILE[${client}]="${tmp}"
        new_tmp tmp; CMDS_FILE[${client}]="${tmp}"

        client_code "${CLIENT_DIRS[${client}]}" > "${CODE_FILE[${client}]}"
        client_render_code "${CLIENT_DIRS[${client}]}" \
            > "${RENDER_FILE[${client}]}"
    done

    #
    # The public API's own text, for the enumeration layer.  Here rather
    # than where it is read, so that the EXIT trap can reach it -- see
    # the note above enumerations().
    #
    strip_comments < <(cat "${ROOT}"/src/*.h "${ROOT}"/src/*/*.h) \
        > "${api_text}"

    #
    # And it has to have found something.
    #
    # Layer 3 walks whatever is in here, so an empty corpus makes it
    # compare nothing and report OK -- which is indistinguishable from
    # every enumeration agreeing.  A moved header, a changed glob or a
    # strip_comments that stopped matching would all land here, and each
    # would quietly retire a whole layer of the check.
    #
    if [[ ! -s "${api_text}" ]]
    then
        echo "client parity: the public API corpus came out empty." >&2
        echo "  Nothing was read from ${ROOT}/src/*.h or ${ROOT}/src/*/*.h," >&2
        echo "  so the enumeration layer would have compared nothing and" >&2
        echo "  said OK.  Refusing rather than reporting a pass." >&2
        exit 1
    fi

    local union
    new_tmp tmp; union="${tmp}"

    for client in "${CLIENT_NAMES[@]}"
    do
        client_kinds "${CODE_FILE[${client}]}" > "${KINDS_FILE[${client}]}"
        client_commands "${CODE_FILE[${client}]}" > "${CMDS_FILE[${client}]}"
    done

    for client in "${CLIENT_NAMES[@]}"
    do
        cat "${KINDS_FILE[${client}]}"
    done | sort -u > "${union}"

    if [[ "${list}" -eq 1 ]]
    then
        for client in "${CLIENT_NAMES[@]}"
        do
            echo "clawtilla-${client} reaches $(wc -l < "${KINDS_FILE[${client}]}") frame kinds:"
            sed 's/^/  /' "${KINDS_FILE[${client}]}"
            echo
        done

        printf 'slash commands:'
        for client in "${CLIENT_NAMES[@]}"
        do
            printf ' %s in %s' "$(wc -l < "${CMDS_FILE[${client}]}")" "${client}"
        done
        echo
        echo

        echo "choice enumerations, and who walks them:"
        local shown
        for shown in $(enumerations)
        do
            local who=""
            for client in "${CLIENT_NAMES[@]}"
            do
                walks_enumeration "${CODE_FILE[${client}]}" "${shown}" \
                    && who="${who:+${who}+}${client}"
            done
            printf '  %-38s %s\n' "${shown}()" "${who:-nobody}"
        done
        echo

        echo "library vocabularies no client may copy:"
        local vocab
        for vocab in "${!VOCABULARIES[@]}"
        do
            printf '  %-24s %s\n' "${vocab}" \
                "$(vocabulary_values "${VOCABULARIES[${vocab}]}" | tr '\n' ' ')"
        done
        echo

        echo "declared affordances ($(IFS='|'; echo "${CLIENT_NAMES[*]}") markers):"
        local aff
        for aff in "${!AFFORDANCES[@]}"
        do
            printf '  %-24s %s\n' "${aff}" "${AFFORDANCES[${aff}]}"
        done
        echo
    fi

    local failures=0

    #
    # Layer 1: every kind any client sends, every client sends -- or has
    # a reason not to in its exception map.  Compared against the union
    # rather than pairwise, because with three clients a pairwise check
    # needs three comparisons to say what this says in one.
    #
    local missing
    local one_kind
    local other
    local holders

    new_tmp one_kind

    for client in "${CLIENT_NAMES[@]}"
    do
        new_tmp tmp; missing="${tmp}"
        comm -23 "${union}" "${KINDS_FILE[${client}]}" > "${missing}"

        [[ -s "${missing}" ]] || continue

        while read -r kind
        do
            [[ -z "${kind}" ]] && continue
            holders=""

            for other in "${CLIENT_NAMES[@]}"
            do
                grep -qx -- "${kind}" "${KINDS_FILE[${other}]}" \
                    && holders="${holders:+${holders}, }clawtilla-${other}"
            done

            echo "${kind}" > "${one_kind}"
            report_missing "clawtilla-${client}" "${holders}" "${one_kind}" \
                "${client^^}_MAY_LACK" || failures=$((failures + $?))
        done < "${missing}"
    done

    #
    # Layer 2: commands, checked from the GTK composer outwards.  GTK is
    # the one with the established set; another client answering
    # something extra is a thing to notice by reading, not a failure.
    #
    for client in "${CLIENT_NAMES[@]}"
    do
        [[ "${client}" == "gtk" ]] && continue

        while read -r command
        do
            [[ -z "${command}" ]] && continue

            printf '  %-28s a command in clawtilla-gtk, missing from clawtilla-%s\n' \
                "${command}" "${client}"
            failures=$((failures + 1))
        done < <(comm -23 "${CMDS_FILE[gtk]}" "${CMDS_FILE[${client}]}")
    done

    #
    # Layer 3: a set of choices the library offers must be offered by
    # every client, or by none.
    #
    # Except the `clawt_lrg_*` families, which are clawtilla-lrg's own
    # settings (motion, material, background) by decision: GTK follows
    # the desktop's animation setting and the web client the browser's,
    # and neither has springs or glass to tune.  Those must be walked by
    # clawtilla-lrg when it is present, and are nobody else's to walk.
    #
    local family
    local walked
    local not_walked

    for family in $(enumerations)
    do
        if [[ "${family}" == clawt_lrg_* ]]
        then
            if [[ -n "${CODE_FILE[lrg]:-}" ]] && \
               ! walks_enumeration "${CODE_FILE[lrg]}" "${family}"
            then
                printf '  %-28s clawtilla-lrg'"'"'s own setting, not walked by clawtilla-lrg\n' \
                    "${family}()"
                failures=$((failures + 1))
            fi
            continue
        fi

        walked=""
        not_walked=""

        for client in "${CLIENT_NAMES[@]}"
        do
            if [[ "${client}" == web && -n "${WEB_MAY_NOT_WALK[${family}]:-}" ]]
            then
                continue
            fi

            if walks_enumeration "${CODE_FILE[${client}]}" "${family}"
            then
                walked="${walked:+${walked}, }clawtilla-${client}"
            else
                not_walked="${not_walked:+${not_walked}, }clawtilla-${client}"
            fi
        done

        [[ -z "${walked}" || -z "${not_walked}" ]] && continue

        printf '  %-28s walked by %s, not by %s\n' \
            "${family}()" "${walked}" "${not_walked}"
        failures=$((failures + 1))
    done

    #
    # Layer 4: and no client may keep its own copy of the values.
    #
    local vocabulary
    local value

    for vocabulary in "${!VOCABULARIES[@]}"
    do
        for value in $(vocabulary_values "${VOCABULARIES[${vocabulary}]}")
        do
            for client in "${CLIENT_NAMES[@]}"
            do
                grep -qF "\"${value}\"" "${CODE_FILE[${client}]}" || continue

                printf '  %-28s clawtilla-%s names it; walk the %s list\n' \
                    "${value}" "${client}" "${vocabulary}"
                failures=$((failures + 1))
            done
        done
    done

    #
    # Layer 5: the declared interface affordances, every client's marker
    # present.  A marker is the field in the client's column; an empty
    # or absent field is a declaration that does not cover that client,
    # which is a failure rather than a pass -- otherwise adding a client
    # would satisfy every affordance by having no markers at all.
    #
    local affordance
    local column
    local -a markers

    for affordance in "${!AFFORDANCES[@]}"
    do
        IFS='|' read -r -a markers <<< "${AFFORDANCES[${affordance}]}"

        for client in "${CLIENT_NAMES[@]}"
        do
            column="$(client_column "${client}")"

            if [[ "${markers[${column}]:-}" == "-" &&
                  -n "${AFFORDANCE_MAY_LACK[${affordance}|${client}]:-}" ]]
            then
                continue
            fi

            if [[ -z "${markers[${column}]:-}" || "${markers[${column}]}" == "-" ]]
            then
                printf '  %-28s declared without a clawtilla-%s marker\n' \
                    "${affordance}" "${client}"
                failures=$((failures + 1))
                continue
            fi

            grep -qF -- "${markers[${column}]}" "${RENDER_FILE[${client}]}" || {
                printf '  %-28s declared, missing from clawtilla-%s\n' \
                    "${affordance}" "${client}"
                failures=$((failures + 1))
            }
        done
    done

    if [[ "${failures}" -gt 0 ]]
    then
        echo
        echo "${failures} capability(ies) exist in some clients and not others."
        echo "Build it in every client, or record the reason in the exception"
        echo "map in tools/clawt-client-parity.sh"
        exit 1
    fi

    #
    # Read once here rather than inside the summary, so that a layer
    # which found nothing to compare can refuse instead of being printed
    # as a cheerful zero.
    #
    local n_enums
    n_enums="$(enumerations | wc -l)"

    if [[ "${n_enums}" -eq 0 ]]
    then
        echo "client parity: no enumerations were found to compare." >&2
        echo "  Every _count()/_nth() pair in the public API is one, and" >&2
        echo "  this tree has a dozen -- so zero means the layer stopped" >&2
        echo "  looking rather than that the clients agree." >&2
        exit 1
    fi

    local summary=""

    for client in "${CLIENT_NAMES[@]}"
    do
        summary="${summary:+${summary}, }$(wc -l < "${KINDS_FILE[${client}]}") kinds and $(wc -l < "${CMDS_FILE[${client}]}") commands in ${client}"
    done

    echo "client parity: OK (${summary}; ${n_enums} enumeration(s), \
${#VOCABULARIES[@]} vocabulary(ies), ${#AFFORDANCES[@]} affordance(s))"
}

main "$@"
