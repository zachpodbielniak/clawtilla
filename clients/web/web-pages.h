/*
 * web-pages.h - Every view, and the routes that reach it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * One clawt_web_register_* per module, called from main().  A module that
 * is not registered serves nothing, and a view listed in ClawtPage
 * that no module renders is a tab leading to an empty page -- so the enum
 * and these functions are meant to be read together.
 */

#pragma once

#include "web-guard.h"
#include "web-ui.h"

G_BEGIN_DECLS

/* ── The frame ───────────────────────────────────────────────────── */

/**
 * clawt_web_sidebar:
 * @app: a #ClawtWebApp
 * @selected: (nullable): the agent being looked at
 * @view: the current view, so the links keep it
 * @look: (nullable): what this browser asked for, or %NULL for the
 *   shipped defaults -- the sidebar reads whether to write each
 *   agent's description under its name
 *
 * The fleet, grouped by team, in the order the daemon returns.
 *
 * Grouping is emitted whenever the team changes rather than gathered
 * here, because `agent.list` returns the fleet already grouped and
 * already ordered.  Sorting it again would be a second answer to what
 * order the fleet is in, and the two would differ the first time
 * somebody reordered it.
 *
 * Returns: (transfer full): the sidebar
 */
HtmxElement *clawt_web_sidebar(ClawtWebApp        *app,
                               const gchar        *selected,
                               ClawtPage           view,
                               const ClawtWebLook *look);

/**
 * clawt_web_topbar:
 * @app: a #ClawtWebApp
 * @agent_id: (nullable): the agent being looked at
 * @view: which tab is current
 *
 * Returns: (transfer full): the title, the view tabs and the actions
 */
HtmxElement *clawt_web_topbar(ClawtWebApp  *app,
                              const gchar  *agent_id,
                              ClawtPage  view);

/* ── Views ───────────────────────────────────────────────────────── */

/**
 * clawt_web_view_body:
 * @app: a #ClawtWebApp
 * @agent_id: (nullable): the selected agent
 * @view: which view to build
 *
 * Dispatches to whichever module owns @view.
 *
 * One place decides this, so a link, a redirect and a refresh all reach
 * the same renderer.  Three call sites choosing for themselves is how a
 * view comes to look different depending on how you arrived at it.
 *
 * Returns: (transfer full): the view's content
 */
HtmxElement *clawt_web_view_body(ClawtWebApp  *app,
                                 const gchar  *agent_id,
                                 ClawtPage  view);

HtmxElement *clawt_web_chat_body(ClawtWebApp *app, const gchar *agent_id);

/**
 * clawt_web_chat_body_full:
 * @app: a #ClawtWebApp
 * @agent_id: (nullable): whose chat
 * @cleared: whether /clear has hidden the transcript on this view
 * @peer: (nullable): a peer conversation, or %NULL for the operator's
 * @session_room: (nullable): a named session's room id, or %NULL for the
 *   main conversation. When set, send and history target that room.
 *
 * Returns: (transfer full): the chat view
 */
HtmxElement *clawt_web_chat_body_full(ClawtWebApp *app,
                                      const gchar *agent_id,
                                      gboolean     cleared,
                                      const gchar *peer,
                                      const gchar *session_room);
/**
 * clawt_web_room_body:
 * @app: a #ClawtWebApp
 * @room_id: (nullable): which room
 *
 * A group room's chat: the transcript and a composer that posts into
 * the room.  A room has exactly one view, because every other page is
 * scoped to an agent.
 *
 * Returns: (transfer full): the room view
 */
HtmxElement *clawt_web_room_body(ClawtWebApp *app, const gchar *room_id);

HtmxElement *clawt_web_agent_body(ClawtWebApp *app, const gchar *agent_id);
HtmxElement *clawt_web_mailbox_body(ClawtWebApp *app, const gchar *agent_id);
HtmxElement *clawt_web_computer_body(ClawtWebApp *app, const gchar *agent_id);

/**
 * clawt_web_computer_view_body:
 * @app: a #ClawtWebApp
 * @agent_id: (nullable): the selected agent
 * @tab: which of the four sub-views to draw
 *
 * The Computer page showing one of its four halves.
 *
 * Returns: (transfer full): the view
 */
HtmxElement *clawt_web_computer_view_body(ClawtWebApp       *app,
                                          const gchar       *agent_id,
                                          ClawtComputerView  tab);
HtmxElement *clawt_web_routines_body(ClawtWebApp *app, const gchar *agent_id);

/**
 * clawt_web_routine_check_line:
 * @app: a #ClawtWebApp
 * @routine: one object of a `routine.list` reply
 *
 * The line a routine's card carries about how it is checked: its kind
 * and, for a conditional one, the last check, its result, the last time
 * it woke the agent (from `routine.history`), and links to its condition
 * and its history.  A simple routine gets its kind and nothing more.
 *
 * Returns: (transfer full): the line
 */
HtmxElement *clawt_web_routine_check_line(ClawtWebApp *app,
                                          JsonObject  *routine);

/**
 * clawt_web_schedule_body:
 * @app: a #ClawtWebApp
 * @agent_id: (nullable): the agent being looked at
 * @request: (nullable): the request, for ?view, ?date, ?agent, ?team,
 *   ?disabled, ?more and ?expand; %NULL draws this week
 *
 * The Schedule page: Day, Week and Month grids and the upcoming runs,
 * built from the lrg schedule model so the three clients draw the same
 * cards.  Every control is a link or a GET form, so it works with
 * JavaScript off.
 *
 * Returns: (transfer full): the view
 */
HtmxElement *clawt_web_schedule_body(ClawtWebApp *app, const gchar *agent_id,
                                     HtmxRequest *request);

/**
 * clawt_web_rehearsals_body:
 * @app: a #ClawtWebApp
 * @agent_id: (nullable): the agent being looked at, which the Rehearse
 *   form preselects; rehearsals themselves are fleet-wide
 * @request: (nullable): the request, for ?id= (the report to open); %NULL
 *   draws the list alone
 *
 * The Rehearsals page (VENTURE #148): every rehearsal kept, from
 * `rehearsal.list`; one report under it, from `rehearsal.get`, with its
 * held calls highlighted; and the Rehearse form.  The list and a running
 * report refresh themselves on the `rehearsal` stream event.
 *
 * Returns: (transfer full): the view
 */
HtmxElement *clawt_web_rehearsals_body(ClawtWebApp *app,
                                       const gchar *agent_id,
                                       HtmxRequest *request);

/**
 * clawt_web_rehearse_card:
 * @app: a #ClawtWebApp
 * @agent_id: (nullable): the agent to preselect
 *
 * The Rehearse form: an agent, a brief and an optional budget, posting
 * to `/rehearsals/start` (`rehearsal.start`).  Drawn on the Rehearsals
 * page and on an agent's page.
 *
 * Returns: (transfer full): the card
 */
HtmxElement *clawt_web_rehearse_card(ClawtWebApp *app, const gchar *agent_id);

/**
 * clawt_web_register_rehearsals:
 * @router: the router
 * @app: a #ClawtWebApp
 *
 * `/rehearsals`, its two live fragments, and the writes: start, cancel,
 * delete, and the Rehearse actions on a routine, a trigger and a task.
 */
void clawt_web_register_rehearsals(HtmxRouter *router, ClawtWebApp *app);

/**
 * clawt_web_triggers_body:
 * @app: a #ClawtWebApp
 * @agent_id: (nullable): the selected agent, which triggers ignore
 *
 * Returns: (transfer full): the triggers page
 */
HtmxElement *clawt_web_triggers_body(ClawtWebApp *app, const gchar *agent_id);

/**
 * clawt_web_skills_body:
 * @app: a #ClawtWebApp
 * @agent_id: (nullable): the selected agent, unused here
 *
 * The fleet's skills, each with its provenance and whatever the scan
 * noticed about it.
 *
 * Returns: (transfer full): the view
 */
HtmxElement *clawt_web_skills_body(ClawtWebApp *app, const gchar *agent_id);
HtmxElement *clawt_web_tasks_body(ClawtWebApp *app, const gchar *agent_id);

/**
 * clawt_web_tasks_page:
 * @app: a #ClawtWebApp
 * @agent_id: (nullable): the agent whose Tasks page this is
 * @request: (nullable): the request, for ?v=list|board|timeline, ?agent,
 *   ?lanes, ?done and ?window; %NULL draws the List
 *
 * The Tasks page: the List (clawt_web_tasks_body()), the agent Board or
 * the Timeline, drawn from task.board.  Every control is a link and the
 * Timeline is a server-drawn SVG, so it works with JavaScript off; the
 * live refresh rides the page's one existing event stream.
 *
 * Returns: (transfer full): the view
 */
HtmxElement *clawt_web_tasks_page(ClawtWebApp *app, const gchar *agent_id,
                                  HtmxRequest *request);

/**
 * clawt_web_board_switcher:
 * @page: (nullable): the agent whose Tasks page this is
 * @current: "list", "board" or "timeline": the tab that is current
 *
 * The List | Board | Timeline links.
 *
 * Returns: (transfer full): the switcher
 */
HtmxElement *clawt_web_board_switcher(const gchar *page, const gchar *current);

/**
 * clawt_web_board_url:
 * @page: (nullable): the agent whose Tasks page to open
 * @agent: (nullable): whose board to show, or %NULL for @page's own
 *
 * Returns: (transfer full): the address of that agent's Board
 */
gchar *clawt_web_board_url(const gchar *page, const gchar *agent);

/** clawt_web_register_board: registers /f/board, the live panel. */
void clawt_web_register_board(HtmxRouter *router, ClawtWebApp *app);
HtmxElement *clawt_web_flow_body(ClawtWebApp *app, const gchar *agent_id);
HtmxElement *clawt_web_activity_body(ClawtWebApp *app, const gchar *agent_id);
HtmxElement *clawt_web_fleet_usage_body(ClawtWebApp *app, const gchar *agent_id);
/**
 * clawt_web_spend_body:
 * @app: a #ClawtWebApp
 * @agent_id: (nullable): the agent whose page the Spend tab is drawn on;
 *   the figures are the fleet's
 * @request: (nullable): the request, for ?period, ?view, ?agent (narrow
 *   to one agent) and ?tag (the series highlighted in the trend); %NULL
 *   draws the defaults
 *
 * The Spend page (docs/spending.org, "The Spend page"): headline cards,
 * a stacked trend per day as inline SVG, and the view's breakdown, all
 * laid out from clawt_usage_chart_model().  Every control is a link, so
 * it works with JavaScript off; the panel refreshes itself on the
 * `spend` stream event.
 *
 * Returns: (transfer full): the view
 */
HtmxElement *clawt_web_spend_body(ClawtWebApp *app, const gchar *agent_id,
                                  HtmxRequest *request);

/** clawt_web_register_spend: registers /f/spend (the panel) and /spend. */
void clawt_web_register_spend(HtmxRouter *router, ClawtWebApp *app);
HtmxElement *clawt_web_grok_body(ClawtWebApp *app, const gchar *agent_id);
HtmxElement *clawt_web_office_body(ClawtWebApp *app, const gchar *agent_id);
/* the drawn office (web-office-view.c): a canvas with OFFICE=1, else a note */
void clawt_web_office_view_add(ClawtWebApp *app, HtmxElement *parent);
void clawt_web_office_view_register(HtmxRouter *router, ClawtWebApp *app);
HtmxElement *clawt_web_decisions_body(ClawtWebApp *app,
                                      const gchar *agent_id);
HtmxElement *clawt_web_memory_body(ClawtWebApp *app, const gchar *agent_id);

/**
 * clawt_web_section_subnav:
 * @agent_id: (nullable): the selected agent
 * @view: the page being shown
 *
 * The row of page tabs under the topbar for @view's section.
 *
 * Returns: (transfer full) (nullable): the row, or %NULL when the
 *   section holds a single page and there is nothing to choose between
 */
HtmxElement *clawt_web_section_subnav(const gchar *agent_id, ClawtPage view);

/* ── Routes ──────────────────────────────────────────────────────── */

void clawt_web_register_fleet(HtmxRouter *router, ClawtWebApp *app);

/**
 * clawt_web_register_views:
 * @router: the router
 * @app: a #ClawtWebApp
 *
 * The `/a/:id/:view` route, which matches everything under an agent.
 *
 * Must be registered *after* every other route beginning `/a/:id/`, or
 * it takes them: the router answers with the first pattern that matches,
 * and an unrecognised view falls back to chat -- so a swallowed route
 * renders the chat page and returns 200 rather than failing.
 */
void clawt_web_register_views(HtmxRouter *router, ClawtWebApp *app);
void clawt_web_register_chat(HtmxRouter *router, ClawtWebApp *app);
void clawt_web_register_agent(HtmxRouter *router, ClawtWebApp *app);
void clawt_web_register_mailbox(HtmxRouter *router, ClawtWebApp *app);
void clawt_web_register_computer(HtmxRouter *router, ClawtWebApp *app);

/**
 * clawt_web_add_browser:
 * @app: the app
 * @parent: where the card goes
 * @agent_id: the agent whose browser it shows
 *
 * The Computer page's Browser view (web-browser.c).
 */
void clawt_web_add_browser(ClawtWebApp *app, HtmxElement *parent, const gchar *agent_id);

/**
 * clawt_web_register_browser:
 * @router: the router
 * @app: the app
 *
 * The Browser view's poll, picture and actions.
 */
void clawt_web_register_browser(HtmxRouter *router, ClawtWebApp *app);
void clawt_web_register_work(HtmxRouter *router, ClawtWebApp *app);

/**
 * clawt_web_register_routine_builder:
 * @router: the router
 * @app: the app
 *
 * The conditional routine builder: `/routines/conditional/new`, the
 * edit page `/routines/:routine/condition`, the history page
 * `/routines/:routine/history`, and the one POST the builder form
 * sends, `/routines/conditional/build`.  The form works without
 * JavaScript; the POST is covered by the same-origin middleware.
 */
void clawt_web_register_routine_builder(HtmxRouter *router,
                                        ClawtWebApp *app);
void clawt_web_register_activity(HtmxRouter *router, ClawtWebApp *app);
void clawt_web_register_fleet_usage(HtmxRouter *router, ClawtWebApp *app);
void clawt_web_register_grok(HtmxRouter *router, ClawtWebApp *app);
void clawt_web_register_office(HtmxRouter *router, ClawtWebApp *app);

/**
 * clawt_web_register_schedule:
 * @router: the router
 * @app: a #ClawtWebApp
 *
 * The Schedule page's routes: /f/schedule, the panel alone, which the
 * page's links ask for through htmx, and /schedule, which sends the
 * browser to the first agent's Schedule tab.  The page itself is
 * /a/:id/schedule, reached through the view route like every tab.
 */
void clawt_web_register_schedule(HtmxRouter *router, ClawtWebApp *app);

/**
 * clawt_web_register_triggers:
 * @router: the router
 * @app: a #ClawtWebApp
 *
 * Registers the trigger routes.
 *
 * They live under `/triggers`, never under `/a/:id`, and are registered
 * before clawt_web_register_views() -- "/a/:id/:view" matches everything
 * below an agent and renders the chat page with a 200, so a route after
 * it is unreachable and looks like a page that renders the wrong thing.
 */
void clawt_web_register_triggers(HtmxRouter *router, ClawtWebApp *app);

/**
 * clawt_web_register_skills:
 * @router: the router
 * @app: a #ClawtWebApp
 *
 * The skills page's actions, and the composer's `/` completions.
 */
void clawt_web_register_skills(HtmxRouter *router, ClawtWebApp *app);
void clawt_web_register_settings(HtmxRouter *router, ClawtWebApp *app);

/**
 * clawt_web_connectors_problem:
 * @app: a #ClawtWebApp
 * @request: the request being answered
 * @problem: what the daemon refused; copied before the page is built
 *
 * The connectors page with a refusal on it, for a handler outside
 * web-settings.c.
 *
 * Returns: (transfer full): the response
 */
HtmxResponse *clawt_web_connectors_problem(ClawtWebApp *app,
                                           HtmxRequest *request,
                                           const gchar *problem);
void clawt_web_register_events(HtmxRouter *router, ClawtWebApp *app);
void clawt_web_register_alerts(HtmxRouter *router, ClawtWebApp *app);

/**
 * clawt_web_register_decisions:
 * @router: the router
 * @app: the client
 *
 * Choices agents need a person to make.  Beside the alerts rather than
 * inside them: an alert is something that happened and a decision is
 * something that needs you, so one badge meaning both would be a badge
 * nobody can act on.
 */
void clawt_web_register_decisions(HtmxRouter *router, ClawtWebApp *app);

/**
 * clawt_web_register_memory:
 * @router: the router
 * @app: a #ClawtWebApp
 *
 * `/memory`: fleet-wide recall and the operator profile.
 *
 * Not under `/a/:id`, because neither is about one agent -- recall
 * searches every room and the profile is the same for the whole fleet.
 * Registered before `/a/:id/:view`, which matches everything below an
 * agent and would swallow it.
 */
void clawt_web_register_memory(HtmxRouter *router, ClawtWebApp *app);
void clawt_web_register_creation(HtmxRouter *router, ClawtWebApp *app);

/**
 * clawt_web_register_review:
 * @router: the router
 * @app: the app
 *
 * The undo route of the agent page's Memory review (web-review.c).  Under
 * `/a/:id/`, so registered before clawt_web_register_views().
 */
void clawt_web_register_review(HtmxRouter *router, ClawtWebApp *app);

/**
 * clawt_web_register_issues:
 * @router: the router
 * @app: the app
 *
 * The Activity page's Scan now (web-issues.c), at `/issues/scan`.
 */
void clawt_web_register_issues(HtmxRouter *router, ClawtWebApp *app);

/**
 * clawt_web_register_rescue:
 * @router: the router
 * @app: the app
 *
 * The chat's first-reply rescue actions (web-rescue.c), at
 * `/a/:id/rescue`; before clawt_web_register_views().
 */
void clawt_web_register_rescue(HtmxRouter *router, ClawtWebApp *app);

/**
 * clawt_web_register_steps:
 * @router: the router
 * @app: the app
 *
 * The Screen view's saved steps (web-steps.c), at
 * `/a/:id/steps/:verb`; before clawt_web_register_views().
 */
void clawt_web_register_steps(HtmxRouter *router, ClawtWebApp *app);

/**
 * clawt_web_add_saved_steps_card:
 * @app: the app
 * @parent: where the card goes
 * @agent_id: whose screen
 *
 * The last turn's desktop input with Save, and every saved list with
 * Replay and Delete.
 */
void clawt_web_add_saved_steps_card(ClawtWebApp *app, HtmxElement *parent,
                                    const gchar *agent_id);

/**
 * clawt_web_add_rescue_card:
 * @app: the app
 * @parent: where the cards go
 * @agent_id: whose turns
 *
 * One card per turn of @agent_id the daemon has offered to rescue, with
 * Stop and a form per model the turn can move to; nothing when there is
 * none.
 */
void clawt_web_add_rescue_card(ClawtWebApp *app, HtmxElement *parent,
                               const gchar *agent_id);

/**
 * clawt_web_add_issues_card:
 * @app: the app
 * @parent: where the card goes
 * @agent_id: (nullable): the agent the page is about, to come back to
 *
 * The Activity page's Issues card: the sentinel's last report.
 */
void clawt_web_add_issues_card(ClawtWebApp *app, HtmxElement *parent,
                               const gchar *agent_id);

/**
 * clawt_web_add_memory_review_card:
 * @app: the app
 * @parent: where the card goes
 * @agent_id: whose journal
 *
 * The agent page's Memory review card: the journal of every memory
 * change, with an Undo per row the daemon would accept.
 */
void clawt_web_add_memory_review_card(ClawtWebApp *app, HtmxElement *parent,
                                      const gchar *agent_id);

/**
 * clawt_web_add_memory_proposals_card:
 * @app: the app
 * @parent: where the card goes
 * @agent_id: whose memories
 *
 * The periodic review's card: the fleet's review model, Review now, and
 * each proposal with Accept and Reject.
 */
void clawt_web_add_memory_proposals_card(ClawtWebApp *app,
                                         HtmxElement *parent,
                                         const gchar *agent_id);
void clawt_web_register_extras(HtmxRouter *router, ClawtWebApp *app);

/*
 * web-matrix-verify.c (VENTURE #476): the Device verification card a
 * Matrix integration's page shows, and its routes.
 */
HtmxElement *clawt_web_matrix_verify_card(ClawtWebApp *app,
                                          const gchar *integration);
void clawt_web_register_matrix_verify(HtmxRouter *router, ClawtWebApp *app);

/*
 * web-calls.c: a line for each call that is on, over any page, with where
 * to read along and a button that hangs up (0.108.0).  The empty slot is in
 * web-ui.c, so that every page can carry it.
 */
HtmxElement *clawt_web_calls_slot_new(const gchar *trigger);
void clawt_web_register_calls(HtmxRouter *router, ClawtWebApp *app);

/*
 * web-verify-prompt.c (VENTURE #716): the Matrix verification prompt, a
 * dialog over whatever page is open.  Every full page carries an empty
 * slot for it (clawt_web_verify_slot_new(), in web-ui.c so every page
 * can draw one); the slot re-fetches /verify/prompt on the `verify`
 * event, and the route answers with the slot again, holding the dialog.
 */
#define CLAWT_WEB_VERIFY_SLOT_ID "verify-prompt"

HtmxElement *clawt_web_verify_slot_new(const gchar *page);
void clawt_web_register_verify_prompt(HtmxRouter *router, ClawtWebApp *app);

/**
 * clawt_web_add_files_card:
 * @app: a #ClawtWebApp
 * @parent: (transfer none): where it goes
 * @agent_id: whose workspace
 *
 * The agent's own org files, and which of them clawtilla writes into.
 */
void clawt_web_add_files_card(ClawtWebApp *app,
                              HtmxElement *parent,
                              const gchar *agent_id);

/**
 * clawt_web_add_memory_card:
 * @app: a #ClawtWebApp
 * @parent: (transfer none): where it goes
 * @agent_id: whose store
 * @query: (nullable): what to search for, or %NULL to list
 *
 * The searchable per-agent memory store.
 */
void clawt_web_add_memory_card(ClawtWebApp *app,
                               HtmxElement *parent,
                               const gchar *agent_id,
                               const gchar *query);

/* ── Shared bits the modules need from each other ────────────────── */

/**
 * clawt_web_send_message:
 * @app: a #ClawtWebApp
 * @request: the request being answered
 * @agent_id: who to send it to
 * @body: what to say
 *
 * Sends one message and re-renders the chat.
 *
 * Shared with /retry, which is the same act with a body read back out of
 * the transcript -- two senders would be two chances for one of them to
 * forget to report the daemon's refusal.
 *
 * Returns: (transfer full): the response
 */
HtmxResponse *clawt_web_send_message(ClawtWebApp *app,
                                     HtmxRequest *request,
                                     const gchar *agent_id,
                                     const gchar *body);

/**
 * clawt_web_param:
 * @params: (element-type utf8 utf8): the route's path parameters
 * @name: which one
 *
 * A path parameter, percent-decoded.
 *
 * The router matches on the raw path, so a parameter arrives still
 * encoded -- and an agent id comes from a config file somebody edits, so
 * it is not necessarily a word.  Reading it raw means an id with a space
 * in it never matches the agent it names.
 *
 * Returns: (transfer full) (nullable): the value
 */
gchar *clawt_web_param(GHashTable *params, const gchar *name);

/**
 * clawt_web_form_value:
 * @request: the request
 * @name: the field
 *
 * A posted field, or %NULL when it was not sent -- which is also the
 * answer for one that came back as a tracked form drew it
 * (clawt_web_form_track()), since the person said nothing about it.
 *
 * Returns: (nullable): the value, borrowed from @request
 */
const gchar *clawt_web_form_value(HtmxRequest *request, const gchar *name);

/**
 * clawt_web_form_flag:
 * @request: the request
 * @name: the field
 *
 * Whether a checkbox was ticked.
 *
 * An unticked checkbox posts nothing, which is indistinguishable from a
 * field that was not on the form -- so clawt_web_switch_field() emits a
 * companion "<name>__present" alongside it, and this reads the pair.
 *
 * Returns: %TRUE if the box was ticked
 */
gboolean clawt_web_form_flag(HtmxRequest *request, const gchar *name);

/**
 * clawt_web_form_had:
 * @request: the request
 * @name: the field
 *
 * Whether the form says anything about @name, ticked or not: it was on
 * the page, and not left as a tracked form drew it.
 *
 * Returns: %TRUE if @name is to be read
 */
gboolean clawt_web_form_had(HtmxRequest *request, const gchar *name);

/**
 * clawt_web_after_action:
 * @app: a #ClawtWebApp
 * @request: the request being answered
 * @agent_id: (nullable): where to go back to
 * @view: which view
 * @toast: (nullable): what to say happened
 *
 * Re-renders the whole page after something changed, with a note.
 *
 * A whole page rather than a fragment because an action changes the
 * sidebar, the topbar and the view at once -- three places, which is
 * three chances for one to be left showing the previous answer.
 *
 * Returns: (transfer full): the response
 */
HtmxResponse *clawt_web_after_action(ClawtWebApp  *app,
                                     HtmxRequest  *request,
                                     const gchar  *agent_id,
                                     ClawtPage  view,
                                     const gchar  *toast);

/**
 * clawt_web_room_notice:
 * @app: a #ClawtWebApp
 * @request: the request being answered
 * @room_id: the room to draw underneath
 * @text: (nullable): what to say
 * @tone: (nullable): "bad" for a refusal, %NULL for a plain note
 *
 * The same, for a room.
 *
 * A room has no agent, so clawt_web_after_action() cannot draw it: that
 * one renders the agent view, and passing %NULL leaves somebody looking
 * at "no agent selected" instead of the conversation they were in.
 *
 * Returns: (transfer full): the response
 */
/**
 * clawt_web_run_skill_command:
 * @app: a #ClawtWebApp
 * @request: the request being answered
 * @agent_id: whose skill it is
 * @name: the command, without its leading slash
 * @arguments: (nullable): the rest of the line
 *
 * Expands one of an agent's skill commands and sends the result.
 *
 * The expansion is the daemon's, never the client's, so both clients
 * send identical text for the same `/name args`.
 *
 * Returns: (transfer full): the response
 */
HtmxResponse *clawt_web_run_skill_command(ClawtWebApp  *app,
                                          HtmxRequest  *request,
                                          const gchar  *agent_id,
                                          const gchar  *name,
                                          const gchar  *arguments);

HtmxResponse *clawt_web_room_notice(ClawtWebApp  *app,
                                    HtmxRequest  *request,
                                    const gchar  *room_id,
                                    const gchar  *text,
                                    const gchar  *tone);

/**
 * clawt_web_error_page:
 * @app: a #ClawtWebApp
 * @request: the request being answered
 * @agent_id: (nullable): where the person was
 * @view: which view
 * @message: what went wrong
 *
 * The same page, with the daemon's own refusal shown on it.
 *
 * The daemon's refusals name what to do next -- which setting, which
 * command, which of three places it looked -- so they are shown as
 * written rather than replaced with a generic failure.
 *
 * Returns: (transfer full): the response
 */
HtmxResponse *clawt_web_error_page(ClawtWebApp  *app,
                                   HtmxRequest  *request,
                                   const gchar  *agent_id,
                                   ClawtPage  view,
                                   const gchar  *message);

/**
 * clawt_web_warning_page:
 * @app: the app
 * @request: the request
 * @agent_id: (nullable): the agent whose page it is
 * @view: the page
 * @message: what to say
 *
 * clawt_web_error_page() for something that was done and came with a
 * refusal: the form is drawn as it now is, not as it was sent.
 *
 * Returns: (transfer full): the response
 */
HtmxResponse *clawt_web_warning_page(ClawtWebApp *app, HtmxRequest *request,
                                     const gchar *agent_id, ClawtPage view,
                                     const gchar *message);

/**
 * clawt_web_notice:
 * @text: what to say
 * @tone: "" for a warning, "bad" or "info"
 *
 * Returns: (transfer full): a banner
 */
HtmxDiv *clawt_web_notice(const gchar *text, const gchar *tone);

/**
 * clawt_web_first_agent:
 * @app: a #ClawtWebApp
 *
 * Returns: (transfer full) (nullable): the id of the first agent listed
 */
gchar *clawt_web_first_agent(ClawtWebApp *app);

/**
 * clawt_web_find_agent:
 * @app: a #ClawtWebApp
 * @agent_id: which one
 *
 * The agent's entry from `agent.list`.
 *
 * Returns: (transfer full) (nullable): a reply whose "agent" member is
 *   the object, or %NULL when there is no such agent
 */
JsonNode *clawt_web_find_agent(ClawtWebApp *app, const gchar *agent_id);

/**
 * clawt_web_chat_interrupt:
 * @app: the web app
 * @request: the request being answered
 * @agent_id: which agent
 *
 * Kills the CLI carrying out this agent's turn, and everything it
 * spawned, leaving the agent itself up.
 *
 * Shared by the composer's Stop button and the `/interrupt` command, so
 * the two cannot come to say different things about what happened.
 *
 * Returns: (transfer full): the chat page, with what happened on it
 */
HtmxResponse *clawt_web_chat_interrupt(ClawtWebApp *app,
                                       HtmxRequest *request,
                                       const gchar *agent_id);

/**
 * clawt_web_warnings:
 * @parent: (transfer none): where to put them
 * @reply: (nullable): a reply that may carry a "warnings" array
 *
 * Shows whatever the daemon warned about.
 *
 * Fleet-level mistakes -- two leads on one team, an agent naming a team
 * nobody declared -- are warnings rather than errors, and the symptom
 * otherwise is work quietly going nowhere.  So they are shown wherever
 * the daemon reports them.
 *
 * Returns: how many were shown
 */
guint clawt_web_warnings(HtmxElement *parent, JsonNode *reply);

/**
 * clawt_web_sidebar_entries:
 * @app: a #ClawtWebApp
 * @find: (nullable): an id to locate
 * @index_out: (out): where @find sits, or -1
 *
 * The sidebar as one ordered list of typed entries -- `a:<agent>` and
 * `r:<room>` -- which is what a reorder frame carries.
 *
 * Returns: (transfer full) (element-type utf8): the entries
 */
GPtrArray *clawt_web_sidebar_entries(ClawtWebApp *app,
                                     const gchar *find,
                                     gint        *index_out);

/**
 * clawt_web_move_entry:
 * @app: a #ClawtWebApp
 * @entries: (element-type utf8): the list from clawt_web_sidebar_entries()
 * @index: which entry to move
 * @direction: "up" or anything else for down
 * @message: (out) (transfer none): what to say afterwards
 *
 * Returns: %FALSE only when the daemon refused the frame
 */
gboolean clawt_web_move_entry(ClawtWebApp  *app,
                              GPtrArray    *entries,
                              gint          index,
                              const gchar  *direction,
                              const gchar **message);


/* ── Files sent with a message (web-files.c) ─────────────────────── */

/**
 * CLAWT_WEB_COMPOSER_MAX_BODY:
 *
 * The largest composer post clawtilla-web takes: four files at
 * #CLAWT_ATTACHMENT_MAX_BYTES and a mebibyte for the text and the
 * multipart framing (138412032 bytes; a plain literal, because the
 * page's script spells it too).  htmx-glib's own default, 64 MiB, was
 * below three files the composer allowed one at a time, and its refusal
 * is a raw 413 on a closed connection, before any handler runs: the
 * typed text was lost with the files, and the per-file "(could not be
 * saved)" listing was never reached (VENTURE #906).  The server is
 * given this cap, and the composer refuses a choice past it before
 * sending anything.
 */
#define CLAWT_WEB_COMPOSER_MAX_BODY 138412032

/**
 * ClawtWebPutFunc:
 * @agent_id: whose exchange the file goes in
 * @name: the file's name, as the browser gave it
 * @bytes: what is in it
 * @user_data: what was passed beside the function
 *
 * Stores one file the way `attachment.put` does.  The routes pass one
 * that calls the daemon; a test passes one that answers by itself.
 *
 * Returns: (transfer full) (nullable): attachment.put's reply, or %NULL
 *   when it was refused
 */
typedef JsonNode *(*ClawtWebPutFunc)(const gchar *agent_id,
                                     const gchar *name,
                                     GBytes      *bytes,
                                     gpointer     user_data);

/**
 * clawt_web_unix_lines:
 * @text: (nullable) (inout): what a form sent, changed in place
 *
 * Takes the carriage returns out of the CRLF line ends a browser puts in
 * a text box it submits by itself, so a file saved from a page with
 * scripts off keeps the line ends it was read with.
 */
void clawt_web_unix_lines(gchar *text);

/**
 * clawt_web_composer_read:
 * @content_type: (nullable): the request's Content-Type
 * @raw: (nullable): the request body
 * @body: (out) (transfer full) (nullable): the typed message, when the
 *   body was multipart; %NULL otherwise (read it as a form value)
 * @error: (out) (optional): return location for a #GError
 *
 * The files a composer post carries, and its text.
 *
 * An empty file input is in every multipart post, as a part with no
 * filename and no bytes; it is dropped here so a plain message does not
 * grow an unnamed "(could not be saved)" line.
 *
 * Returns: (transfer full) (element-type HtmxUploadedFile) (nullable):
 *   the chosen files (empty for a urlencoded post), or %NULL when the
 *   multipart body could not be read
 */
GPtrArray *clawt_web_composer_read(const gchar  *content_type,
                                   GBytes       *raw,
                                   gchar       **body,
                                   GError      **error);

/**
 * clawt_web_room_file_agent:
 * @members: (nullable): a room's `members`, as room.list gives them
 *
 * The one agent a room's uploads are filed under.
 *
 * `attachment.put` writes into a single agent's exchange, so a room can
 * take files only when exactly one agent is in it; with more, the file
 * would be reachable by one of them and invisible to the rest.
 *
 * Returns: (transfer full) (nullable): that agent's id, or %NULL when
 *   the room has none or several
 */
gchar *clawt_web_room_file_agent(JsonArray *members);

/**
 * clawt_web_body_with_files:
 * @agent_id: whose exchange the files go in
 * @body: (nullable): what was typed
 * @files: (element-type HtmxUploadedFile) (nullable): what was chosen
 * @put: (scope call): stores one file
 * @user_data: passed to @put
 *
 * The message to send: @body, then the attachment block naming every
 * file, built with clawt_attachment_block_new() so it is spelled exactly
 * as the GTK and lrg clients spell it.  A file @put refuses, an empty
 * one, or one over #CLAWT_ATTACHMENT_MAX_BYTES is listed as "(could not be
 * saved)" rather than dropped.
 *
 * Returns: (transfer full): the body for `msg.send`
 */
gchar *clawt_web_body_with_files(const gchar      *agent_id,
                                 const gchar      *body,
                                 GPtrArray        *files,
                                 ClawtWebPutFunc   put,
                                 gpointer          user_data);

/**
 * clawt_web_files_grid:
 * @items: (nullable): `attachment.list`'s `items`
 * @texts: (nullable) (element-type utf8 utf8): the first lines of each
 *   text file, by id, from `attachment.thumbnail`
 *
 * A conversation's files as a grid of tiles: a picture for an image,
 * the first page for a PDF (from /f/attachment/<id>/thumb), the first
 * lines for a text file, and a label otherwise.  Each name opens the
 * file through /f/attachment/<id>; a file that is gone, or named only
 * by a host path, is a name with nothing to click.
 *
 * Built from htmx-glib's own elements only, so a test can render it
 * without the rest of the client.
 *
 * Returns: (transfer full): the grid
 */
HtmxElement *clawt_web_files_grid(JsonArray *items, GHashTable *texts);

/* Register the shared destination search entry point. */
void clawt_web_register_navigation(HtmxRouter *router, ClawtWebApp *app);

G_END_DECLS
