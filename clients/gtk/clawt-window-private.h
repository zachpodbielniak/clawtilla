/*
 * clawt-window-private.h - What the GTK client's pages share
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * #ClawtWindow is one object with one instance struct, and every page of
 * the window reads and writes it.  That struct lived in clawt-window.c
 * while every page was built there too; each page is a file of its own
 * now, so it lives here.
 *
 * Client-internal, on purpose: it is not in PUBLIC_HEADERS, <clawtilla.h>
 * does not name it, and nothing under src/ may include it.  The library
 * must not link GTK, and this header is the line that says so.
 *
 * A function here is one that more than one of those files calls.  A
 * helper only one page uses stays static in that page's file, where the
 * next person to change it can see every caller at once.
 */

#pragma once

#include "clawt-gtk.h"

G_BEGIN_DECLS

/*
 * The provider and model rows, and the free-text row that appears when a
 * model is not in the catalogue.
 *
 * Shared by the create dialog and the agent inspector: the rules for
 * which models a provider runs belong in one place, or the two views
 * drift and one of them starts offering combinations that cannot work.
 */
typedef struct {
    ClawtWindow *window;
    GtkWidget   *provider_row;
    GtkWidget   *model_row;
    GtkWidget   *model_entry;
    JsonNode    *catalog;
} ModelChooser;

/*
 * The container image, as a list plus a way to type one that is not on
 * it.
 *
 * The catalogue is a suggestion, never a restriction -- any reference
 * podman can pull is valid -- so the last entry is always "Other" and
 * selecting it reveals a free-text row.  The daemon merges the user's
 * own images from defaults.container_images into the list before it gets
 * here, so this does not need to know where an entry came from.
 */
typedef struct {
    ClawtWindow *window;
    GtkWidget   *row;
    GtkWidget   *entry;
    JsonNode    *catalog;
} ImageChooser;

/*
 * "Is the reader at the live edge", for a transcript that grows.
 *
 * The chat had this and the Flow tab did not, and the difference was
 * not cosmetic: Flow rebuilt its whole transcript on every fleet event
 * and left the new box at offset zero, so any message anywhere in the
 * fleet threw the reader to the top of a two-hundred-message
 * conversation.  One implementation now, held once per transcript,
 * because a second copy of this is what the two row builders already
 * drifted into.
 *
 * `armed` is what the chat draws about not following -- the pill and
 * the rule -- and is NULL for a view that draws neither.  Nothing here
 * owns anything: both pointers are to objects that outlive the struct,
 * which is embedded in #ClawtWindow.
 */
typedef struct {
    ClawtWindow       *window;
    GtkScrolledWindow *scroll;
    gboolean           following;
    void             (*armed)(ClawtWindow *self);
} ClawtGtkFollow;

/*
 * Every view that rebuilds a list from a daemon reply needs one of these.
 *
 * clawt_window_request() iterates the main context while it waits, and the
 * client delivers events from an idle, so an event handler runs in the
 * middle of the rebuild -- and calls the same refresh again.  The inner
 * call emptied the list and refilled it, then the outer call carried on
 * appending from where it was, which showed the tail of the fleet twice.
 */
typedef enum {
    CLAWT_REFRESH_AGENTS,
    CLAWT_REFRESH_SELECTED,
    CLAWT_REFRESH_MAILBOX,
    CLAWT_REFRESH_TASKS,
    CLAWT_REFRESH_ACTIVITY,
    CLAWT_REFRESH_DECISIONS,
    CLAWT_REFRESH_FLOW,
    CLAWT_REFRESH_IMAGES,
    CLAWT_REFRESH_INTEGRATIONS,
    CLAWT_REFRESH_ROUTINES,
    CLAWT_REFRESH_TRIGGERS,
    CLAWT_REFRESH_CONNECTORS,
    CLAWT_REFRESH_TEAMS,
    CLAWT_REFRESH_SPENDING,
    CLAWT_REFRESH_ORCHESTRATION,
    CLAWT_REFRESH_SHARED_FOLDERS,
    CLAWT_REFRESH_SKILLS,
    CLAWT_REFRESH_RECALL,
    CLAWT_REFRESH_OPERATOR,
    CLAWT_REFRESH_SCREEN,
    CLAWT_REFRESH_COMPUTER_MOUNTS,
    CLAWT_REFRESH_EXCHANGE,
    CLAWT_REFRESH_FLEET,
    CLAWT_REFRESH_GROK,
    CLAWT_REFRESH_DEVICES,
    CLAWT_REFRESH_FEDERATION,
    CLAWT_REFRESH_OFFICE,
    CLAWT_REFRESH_SCHEDULE,
    CLAWT_REFRESH_REHEARSALS,
    CLAWT_REFRESH_SPEND,
    CLAWT_N_REFRESH
} ClawtRefreshKind;

/* What the Agent page was drawn from; gtk-inspector.c's own. */
typedef struct _InspectorPage InspectorPage;
typedef struct _InspectorEdits InspectorEdits;

/* gtk-call.c's own. */
typedef struct _ClawtGtkCall ClawtGtkCall;

struct _ClawtWindow {
    AdwApplicationWindow parent_instance;

    gboolean           closing;         /* closed inside a wait; hidden */
    ClawtClient       *client;

    /*
     * Which daemon, and the ones this person has saved.
     *
     * The window holds the profile alongside the client rather than
     * deriving it: a ClawtClient knows a host and a port, not the name
     * somebody gave that machine, and a header bar reading "100.72.0.41"
     * is the address a person saved a name to avoid.
     */
    GPtrArray         *connections;         /* ClawtConnection*, owned */
    ClawtConnection   *active_connection;   /* owned */
    gchar             *local_socket;        /* whatever --socket said */
    GtkWidget         *connection_button;
    GtkWidget         *connection_list;

    /*
     * What the daemon is doing that this window is not.
     *
     * Auto-reconnect is right, and silence while it happens is
     * indistinguishable from a fleet that has gone quiet: the agent list
     * is the last one received, no event arrives, and nothing says why.
     * The banner is the one place that says so -- and the same place
     * says when the daemon is a different version from this client,
     * which is otherwise found out by whichever feature happens to be
     * refused first.
     */
    GtkWidget         *connection_banner;
    gchar             *daemon_version;      /* what control.status said */
    gchar             *daemon_update;       /* a newer version, or NULL */

    /*
     * Whether this window has ever had a daemon on the other end.
     *
     * The two states read identically from the client -- disconnected,
     * a retry scheduled -- and they need opposite sentences.  "Lost the
     * connection" is wrong and confusing for a window that was opened
     * against a daemon which was never running: nothing was lost, and
     * the useful advice is to start it or to pick another machine,
     * neither of which "trying again" suggests.
     */
    gboolean           connected_once;

    /*
     * Whether active_connection came from the last-connection file
     * rather than from anything typed (clawt_connection_choose()'s
     * from_last), and the bar drawn instead of the banner when
     * clawt_connection_offer_local() says to offer Use Local.  AdwBanner
     * holds one button and that state needs two -- the way back to
     * Local and the rest of the connections -- so it is a bar of its
     * own.  Cleared by any switch: after one, the person chose.
     */
    gboolean           connection_remembered;
    GtkWidget         *remembered_bar;      /* a GtkRevealer */
    GtkWidget         *remembered_label;

    /*
     * What the last probe found for each saved connection, by name.
     *
     * Kept rather than asked for on every redraw: a probe is a network
     * round trip and the menu is rebuilt whenever the editor saves. An
     * entry nobody has probed yet is simply absent, which the row draws
     * as "not checked" -- a client asserting "unreachable" about
     * something it has not asked is worse than saying nothing.
     */
    GHashTable        *connection_status;   /* name -> ClawtConnectionStatus* */

    /*
     * Two toast overlays, because one cannot mean two places.
     *
     * `toasts` wraps the chat page's transcript region, so a toast lands
     * above the composer rather than over the text being typed.
     * `page_toasts` wraps the stack for every other page, where the
     * bottom of the page is the right place and there is nothing to
     * cover.  clawt_window_toast() picks between them.
     */
    /*
     * The two clamps that carry the chat measure.
     *
     * Held because AdwClamp takes a *property*, not a stylesheet: a
     * measure changed in the settings would otherwise reach the file
     * and the CSS and not the widget, so the control would appear to do
     * nothing until the page was rebuilt.  That is the same "saved but
     * nothing rewrote what it produces" gap agent.set had.
     */
    GtkWidget         *transcript_clamp;
    GtkWidget         *composer_clamp;
    GtkWidget         *flow_clamp;

    /*
     * A measure push owed to the clamps (#479).
     *
     * A scrolled window learns its new width inside its own allocation,
     * and that is no place to write a clamp's maximum-size: the write
     * lands in a pass that has already placed the clamp.  So the width
     * notify only records that a push is owed, as one handler on the
     * frame clock's ::layout, run after GTK's own; the push then happens
     * once the allocation is over and asks for one more layout in the
     * same frame.  Non-zero while one is owed, so a drag that notifies
     * on every step still owes one push, not one per step.  The clock is
     * held for as long as the handler is connected to it.
     */
    gulong             measure_layout_id;
    GdkFrameClock     *measure_clock;

    /*
     * The decisions page reads its column from the same resolver, and
     * so needs the same pair: the clamp to size, and the scroller whose
     * viewport it resolves against.
     */
    GtkWidget         *decision_clamp;
    GtkScrolledWindow *decision_scroll;

    /*
     * The two scrolled windows the measure is a share of.
     *
     * A share is only a number once there is something to take it of,
     * so the column has to be recomputed whenever the page is
     * re-allocated -- and GtkWidget offers no way to hear about that.
     * `notify::width` is the obvious hook and is a trap: measured
     * against real GTK4 across four hand-driven allocations it fired
     * **zero** times, while the scrolled window's own horizontal
     * adjustment fired four for four and reported the allocated width
     * exactly.  Following the adjustment is the same answer the
     * vertical case here already needed, for the same reason.
     *
     * The composer takes the *transcript's* viewport width rather than
     * its own container's, because the two must be one column: sharing
     * a number is what keeps the box you type into standing on the
     * words above it.
     */
    GtkWidget         *chat_scroll;

    AdwToastOverlay   *toasts;
    AdwToastOverlay   *page_toasts;

    /*
     * The last toast, so an identical one arriving while it is still on
     * screen is not stacked behind it.  Judged by
     * clawt_toast_should_show(); monotonic, because a wall clock stepped
     * backwards would silence every toast until it caught up.
     */
    gchar             *last_toast;
    gint64             last_toast_at;
    AdwOverlaySplitView *split;

    /*
     * Whether each split's sidebar is meant to be showing.
     *
     * AdwOverlaySplitView writes show-sidebar itself when it stops being
     * collapsed, so the widget can only be asked what the toolkit last
     * did -- never what the operator chose.  These remember the choice
     * and the notify::collapsed handlers put it back.
     *
     * `sidebar_transient` covers the one write the client makes for
     * reasons of its own, which is not a choice and must not be recorded
     * as one.
     */
    gboolean           sidebar_open;
    gboolean           alerts_open;
    gboolean           sidebar_transient;
    /*
     * The drag handle on the fleet list's trailing edge, and the drag
     * that is in progress.  The width is remembered on drag-end, not on
     * each motion.  sidebar_still is the previous click that did not
     * move, so a second one inside the double-click time resets.
     */
    GtkWidget         *sidebar_handle;
    gdouble            sidebar_drag_from;
    gdouble            sidebar_drag_offset;
    gboolean           sidebar_dragging;
    gboolean           sidebar_drag_moved;
    gint64             sidebar_still_at;
    gboolean           sidebar_still;
    gboolean           sidebar_key_dirty;
    gint               sidebar_key_width;
    gint               sidebar_last_width;
    GtkListBox        *sidebar;

    /*
     * The scroller the sidebar lives in, kept because two things have to
     * address it rather than the list inside it.
     *
     * A GtkScrolledWindow scrolls whatever takes the keyboard focus into
     * view, and the *list* is a focusable widget whose top is y=0 -- so
     * anything that focuses the list as a whole scrolls the fleet back
     * to its first agent.  The context menu did exactly that by being
     * parented to the list, and a rebuild did it by letting the focus
     * land on a row after destroying the one that had it.  Both now go
     * through this widget: the menu hangs off the scroller, which is
     * outside the scrolling area, and a rebuild parks the focus here
     * while the rows underneath it are replaced.
     */
    GtkWidget         *sidebar_scroll;

    /*
     * The switcher, two deep.
     *
     * `pages` holds one child per #ClawtSection and is what the header
     * bar's switcher drives.  A section with more than one page holds an
     * #AdwViewSwitcher of its own over `section_stacks[section]`; a
     * section that is a single page holds that page directly and has no
     * inner stack, so there is no row of one tab.
     *
     * The arrays are sized by clawt_section_count() and
     * clawt_page_count() and indexed by the enumeration value, which
     * tests/test-sections.c pins to the table's order.  Sized rather
     * than fixed because a page added to the library must not need a
     * number changed here to be reachable.
     */
    AdwViewStack      *pages;
    AdwViewStack     **section_stacks;
    AdwViewStackPage **section_tabs;
    AdwViewStackPage **page_tabs;

    /*
     * What each page's tab is claiming, kept so a section's own tab can
     * be the sum of its children.
     *
     * A badge on a page nested one level down is invisible until
     * somebody opens the section, which for Decisions would defeat the
     * point of having one -- an agent waiting on a person has to be
     * visible without anybody thinking to look.
     */
    guint             *page_badges;
    gboolean          *page_attention;

    /*
     * Settings, while it is open.
     *
     * The progress bars are held by name so a download event can move the
     * right one without rebuilding the list: a 500 MB image emits a
     * hundred of them, and rebuilding on each would fight whatever the
     * person is doing in that window.
     */
    AdwDialog         *settings;
    /*
     * Appearance, held for the life of the window rather than the life
     * of the settings dialog: the dialog is a live preview, so its
     * controls edit this and every edit is applied and saved at once.
     */
    ClawtAppearance   *appearance;
    ClawtAppearance   *appearance_baseline; /* defaults, for a load that lands late */
    ClawtAppearanceWriter *appearance_writer;
    gpointer           appearance_load; /* in flight; not touched once dead */
    gpointer           appearance_gate; /* GApplication hold; owned by the io */
    gint               appearance_gen;
    GtkWidget         *settings_images;
    GtkWidget         *settings_integrations;
    GtkWidget         *settings_teams;
    GtkWidget         *settings_projects;
    GtkWidget         *settings_history;
    GtkWidget         *settings_folders;
    GtkWidget         *settings_egress;       /* egress.allow, a list */
    GtkWidget         *settings_egress_entry; /* the entry it adds from */
    GtkWidget         *settings_spending;
    GtkWidget         *settings_spending_period;
    GtkWidget         *settings_spending_group;
    GtkWidget         *settings_spending_unpriced;
    gint64             settings_spending_since;
    /* the acknowledgement-check model row, and whether a refresh is writing it */
    GtkWidget         *settings_ack_model;
    gboolean           settings_ack_loading;

    /*
     * The tree budget's entry, and the group the per-room thread caps
     * are drawn into -- rebuilt on every refresh, so the rows it holds
     * are tracked to be removed again.
     */
    GtkWidget         *settings_tree_budget;
    GtkWidget         *settings_rounds_group;
    GPtrArray         *settings_rounds_rows;
    GtkWidget         *settings_connectors;
    /*
     * The integration broker's row on the Connectors page, and its
     * buttons, made sensitive from each broker.status.
     */
    GtkWidget         *settings_broker_row;
    GtkWidget         *settings_broker_dashboard;
    GtkWidget         *settings_broker_start;
    GtkWidget         *settings_broker_stop;
    GtkWidget         *settings_broker_restart;
    /* broker.serve's switch (0.80.0); updating guards redraws from a toggle */
    GtkWidget         *settings_broker_serve;
    gboolean           settings_broker_serve_updating;
    /*
     * The fleet's Stalwart and agents' inboxes, on the same page
     * (0.79.0): the server's row and buttons from mailserver.status, the
     * inbox list from inbox.list -- both from memory, never a mail call.
     */
    GtkWidget         *settings_mailserver_row;
    GtkWidget         *settings_mailserver_start;
    GtkWidget         *settings_mailserver_stop;
    GtkWidget         *settings_mailserver_restart;
    GtkWidget         *settings_inboxes;
    /*
     * The two directory thresholds on the Connectors page, and whether
     * a refresh is the one writing them -- so filling the rows from the
     * daemon's answer is not taken for somebody changing them.
     */
    GtkWidget         *settings_directory_min_tools;
    GtkWidget         *settings_directory_min_chars;
    GtkWidget         *settings_max_result_bytes;
    gboolean           settings_directory_syncing;
    GtkWidget         *settings_devices;
    GtkWidget         *settings_devices_pair;
    GtkWidget         *settings_federation;           /* linked fleets */
    GtkWidget         *settings_federation_self;      /* this fleet */
    GtkWidget         *settings_federation_activity;  /* the audit */
    GtkWidget         *settings_federation_rules; /* federation.rules, editable (0.72.0) */
    GtkWidget         *settings_federation_invite;
    GtkWidget         *settings_federation_accept;
    GtkListBox        *routine_list;
    GtkListBox        *trigger_list;
    GtkListBox        *delivery_list;
    GtkWidget         *settings_catalog_row;
    GtkWidget         *settings_url_row;
    JsonNode          *settings_catalog;
    GHashTable        *settings_bars;

    /* Chat */
    GtkBox            *transcript;
    GtkScrolledWindow *transcript_scroll;
    ClawtGtkFollow     chat_follow;

    /*
     * The two halves of "something arrived while you were reading".
     *
     * They are driven from one place -- set_following() -- because a
     * marker with no pill, or a pill with no marker, is worse than
     * neither: each would be telling the operator something the other
     * contradicts.
     */
    GtkRevealer       *jump_revealer;
    GtkWidget         *unread_marker;    /* borrowed; owned by transcript */

    /*
     * What the agent is doing right now, drawn at the live end of the
     * transcript while a turn runs.
     *
     * Only the *running* turn is held here.  Everything older is drawn
     * straight into the transcript, interleaved with the messages by
     * time, when the conversation is rebuilt -- so this list is what a
     * turn is currently adding to and nothing else.
     *
     * The widget is borrowed; the transcript owns it.  When the turn
     * settles the pointer is dropped and the widget stays: the steps
     * are how the answer came about, and removing them the moment it
     * arrives takes the working away and leaves the conclusion.
     */
    GtkWidget         *steps_block;      /* borrowed; owned by transcript */
    GPtrArray         *steps;            /* ClawtTurnStep*, the shown room's */

    /*
     * The decisions drawn inline in the shown room, id -> card.
     *
     * A second view of each record, not a copy: the card holds the
     * #ClawtDecision it was last drawn from and redraws in place when a
     * `decision.settled` about it arrives, however it was settled.  The
     * widgets are borrowed -- the transcript owns them -- so the table
     * is emptied wherever the transcript is (clawt_gtk_reset_transcript()).
     */
    GHashTable        *inline_decisions;

    /*
     * Matrix verification prompts (VENTURE #716): which flows have a
     * dialog, decided by the shared tracker, and the dialogs themselves,
     * decision id -> AdwDialog (borrowed: each dialog is the window's).
     */
    ClawtVerifyPrompts *verify_prompts;
    GHashTable        *verify_dialogs;

    GtkTextView       *entry;
    GtkWidget         *placeholder;
    GtkLabel          *streaming;

    /* Inspector */
    GtkBox            *inspector;
    GtkWidget         *name_row;
    GtkWidget         *description_row;

    /*
     * The skills this agent is assigned, comma-separated.
     *
     * A hand-built row rather than a generated one, because the
     * schema walk below deliberately skips `agents.*` keys -- and
     * because a list of names needs the sentence about a name that
     * matches nothing, which a generated row cannot carry.
     */
    GtkWidget         *skills_row;
    /* The agent's action rules, MATCH=MODE, comma-separated like skills. */
    GtkWidget         *policy_row;
    GtkWidget         *effort_row;
    GtkWidget         *review_by_row;
    GtkWidget         *display_backend_row;
    GtkWidget         *display_resolution_row;
    GtkWidget         *acp_command_row;  /* model.command */
    GtkWidget         *refused_drafts_row;  /* model.refused_drafts */
    /*
     * Which login the agent's CLI uses. The ids are kept beside the
     * combo because its labels say more than the id ("work -- Claude
     * Code") and saving needs the id back.
     */
    GtkWidget         *account_row;
    GPtrArray         *account_ids;
    /*
     * Whose page is drawn, and what each setting on it holds on the
     * daemon: what Save compares with (gtk-inspector.c).
     */
    InspectorPage     *inspector_page;
    InspectorEdits    *inspector_edits;   /* while it is drawn again */

    /*
     * model.fallbacks: the expander holding the editor (weak), its
     * entries (FallbackEntry*, owned), the model.list and account.list
     * every entry is drawn from, and the list as agent.show spelled it
     * -- NULL when it could not be read, which leaves the editor shut
     * rather than offering to save over a list it cannot show.
     */
    GtkWidget         *fallbacks_row;
    GPtrArray         *fallback_entries;
    GPtrArray         *fallback_rows;       /* borrowed: what was added to the expander */
    JsonNode          *fallback_catalog;
    JsonNode          *fallback_accounts;
    gchar             *fallbacks_saved;
    /* "On fallback" in the inspector's Agent group; weak, hidden while not */
    GtkWidget         *failover_row;
    GtkWidget         *use_row;       /* computer.use: a shared machine */
    GPtrArray         *use_ids;
    GtkWidget         *computer_row;
    GtkWidget         *restart_row;
    GtkWidget         *autostart_row;
    GtkWidget         *confine_row;   /* runtime.confine, as a switch */
    GtkWidget         *confine_tools_row;   /* computer.confine_tools */
    GtkWidget         *network_row;   /* runtime.network, as a combo */
    GtkWidget         *chief_row;
    GtkWidget         *manage_fleet_row;
    GtkWidget         *team_row;
    GtkWidget         *team_role_row;
    GtkWidget         *steer_row;      /* agents.steer, walked from libclawt */
    GtkWidget         *crosstalk_row;  /* crosstalk_summary, likewise */
    GtkWidget         *crosstalk_to_row;  /* crosstalk_summary_to, likewise */
    GStrv              team_ids;

    /*
     * The rows built straight from the schema, and the key each one
     * sets. Everything else in the inspector is hand-built, because it
     * has copy worth writing by hand; these are the options that had no
     * UI at all until the schema could say what an agent calls them.
     */
    GPtrArray         *schema_rows;         /* SchemaRow*, owned */
    GHashTable        *collapsed_teams;   /* team id -> GINT_TO_POINTER(1) */
    GPtrArray         *fed_filter;        /* the fleet chips switched on (terms) */
    JsonArray         *fed_fleets;        /* agent.list's fleets, last seen */
    GtkWidget         *fed_banner;        /* "in Acme · limited · ..." over a fed: chat */
    gboolean           fed_show_hidden;
    gboolean           fed_more_filters;  /* owner and tag chips drawn */
    ModelChooser       inspector_models;
    ImageChooser       inspector_image;
    gchar             *inspector_computer;   /* the selected agent's type */
    /*
     * The inspector's "Waiting for" list, refilled on its own by
     * `wait.changed` so an event never rebuilds the form somebody may be
     * editing above it.  Weak: the inspector is rebuilt wholesale and
     * takes the list with it.
     */
    GtkListBox        *inspector_waits;
    /*
     * The inspector's "Memory review" list (gtk-review.c), refilled on
     * its own by `memory.changed`.  Weak, for the same reason.
     */
    GtkListBox        *inspector_memory_review;
    /*
     * The review's proposals under it (memories.review.model): the
     * setting, Review now, and an Accept and a Reject per proposal.
     * Weak, like the list above; the flag keeps a rebuild of the model
     * choice from saving the value it is only displaying.
     */
    GtkListBox        *inspector_memory_proposals;
    gboolean           inspector_review_loading;
    /*
     * The Activity page's Issues (gtk-issues.c): the sentinel's report,
     * and the line above it saying how old it is.
     */
    GtkListBox        *issues_list;
    /*
     * The chat's first-reply rescue card (gtk-rescue.c), above the
     * composer; hidden while there is no offer for the selected agent.
     */
    GtkWidget         *rescue_box;
    guint              rescue_generation;   /* which refresh owns the card */
    /*
     * The Screen view's saved steps (gtk-steps.c): the last turn's line,
     * the name field and Save, and the saved lists.
     */
    gchar             *steps_agent;       /* whose steps are shown */
    GtkWidget         *steps_last;
    GtkWidget         *steps_name;
    GtkWidget         *steps_save;
    GtkWidget         *steps_list;
    GtkWidget         *issues_status;
    ImageChooser       inspector_disk;
    GtkWidget         *vm_cpus_row;
    GtkWidget         *vm_memory_row;
    GtkWidget         *vm_disk_row;
    GtkWidget         *vm_resolution_row;
    GtkWidget         *vm_ssh_host_row;
    GtkWidget         *vm_desktop_row;
    GtkWidget         *vm_desktop_input_row;
    /*
     * When the machine starts, its podman limits and an ssh machine's
     * wake command.  Each is NULL unless the daemon reported the member
     * behind it.
     */
    GtkWidget         *computer_start_row;
    GtkWidget         *container_pids_row;
    GtkWidget         *container_memory_row;
    GtkWidget         *container_swap_row;
    GtkWidget         *container_cpus_row;
    GtkWidget         *container_cpu_weight_row;
    GtkWidget         *container_cpuset_row;
    GtkWidget         *ssh_wake_row;
    GtkWidget         *mount_source_row;
    GtkWidget         *mount_target_row;
    GtkWidget         *mount_mode_row;
    GtkWidget         *mount_relabel_row;

    /* Mailbox */
    gchar             *mailbox_agent;     /* whose items are listed */
    GtkListBox        *mailbox_list;
    GtkLabel          *mailbox_summary;

    /* Computer */
    GtkEntry          *exec_entry;
    GtkTextView       *exec_output;
    GtkLabel          *computer_state;
    AdwViewStack      *computer_stack;
    AdwViewStackPage  *computer_screen_page;
    AdwViewStackPage  *computer_browser_page;

    /* gtk-browser.c: the Browser view, polled while it is showing */
    GtkEntry          *browser_entry;
    GtkLabel          *browser_line;
    GtkPicture        *browser_picture;
    gchar             *browser_agent;
    guint              browser_tick;
    guint              browser_generation;
    gboolean           browser_in_flight;
    gboolean           browser_again;
    /* The vault entries this agent may have filled: names, never values */
    GtkBox            *browser_secrets;
    JsonObject        *browser_vault;     /* the last vault.list reply, owned */
    gboolean           browser_vault_filling;   /* drawing it: toggles are not the person */
    guint              browser_grants;    /* agent.set still unanswered */
    GtkListBox        *computer_mount_list;
    GtkListBox        *exchange_list;

    /*
     * The screen, and whether this window is one of the things making
     * the daemon grab it.
     *
     * @screen_watching is recorded when the subscribe is *sent* rather
     * than when it succeeds: a client that only remembered a successful
     * one would ask again on every refresh against an agent that has no
     * screen, which is the shape the event subscription was already
     * bitten by.
     */
    GtkPicture        *screen_picture;
    GtkLabel          *screen_status;
    GtkWidget         *screen_take;
    GtkWidget         *screen_release;
    GtkWidget         *screen_viewer_button;
    GtkEntry          *screen_input;
    GtkEntry          *screen_click;
    gchar             *screen_agent;
    gchar             *screen_viewer;
    gboolean           screen_watching;
    gboolean           screen_held;

    /* Tasks */
    GtkListBox        *task_list;

    /*
     * The "Problems to look at" group above the tasks: the incident
     * settings and every open incident, each with its Retry.
     */
    GtkListBox        *incident_list;

    /*
     * The line over both lists saying how far back they reach:
     * clawt_held_since_caption(), from task.list's `since`.
     */
    GtkWidget         *tasks_since;
    GtkListBox        *activity_list;

    /* The Fleet page (gtk-fleet.c). */
    GtkListBox        *fleet_warnings; /* the daemon's fleet warnings */
    GtkListBox        *fleet_list;
    GtkWidget         *fleet_period;
    GtkWidget         *fleet_summary;
    GtkWidget         *fleet_budget;
    GtkWidget         *fleet_strip;
    GtkWidget         *fleet_stop_idle;
    GtkWidget         *fleet_limits;   /* a box of login cards */

    /* The Office page (gtk-office.c). */
    GtkListBox        *office_list;
    GtkListBox        *office_controls;
    GtkWidget         *office_status;
    GtkWidget         *office_view_slot;  /* where clawtilla-office is embedded */
    gpointer           office_view;       /* gtk-office-view.c's state, or NULL */

    /* The Grok page (gtk-grok.c). */
    GtkWidget         *grok_status;
    GtkListBox        *grok_bot_list;
    GtkListBox        *grok_job_list;
    GtkWidget         *grok_bot_row;
    GtkWidget         *grok_agent_row;
    GtkWidget         *grok_context_row;
    GtkTextView       *grok_instructions;
    GtkWidget         *grok_send;
    GHashTable        *activity_expanded;  /* agent\x1froom of rows left open */
    guint              activity_tick;      /* ages while the page is up */

    /*
     * The sidebar's waiting dots (#198 #306): one ticker for every row
     * and team header, running only while some agent is waiting.
     */
    ClawtRosterTicker *roster_ticker;

    /*
     * Choices agents are waiting on somebody for.
     *
     * Its own page rather than a section of the alerts panel: an alert
     * is something that happened and a decision is something that needs
     * you, and one surface meaning both is one badge nobody can act on.
     */
    GtkListBox        *decision_list;

    /*
     * The memory page: what the fleet said, and what it believes about
     * the person running it.
     *
     * Not per-agent, which is why it is not on the inspector: recall
     * searches every room in every session, and the operator profile is
     * the same for the whole fleet.
     */
    GtkWidget         *recall_entry;
    GtkListBox        *recall_list;
    GtkWidget         *operator_view;
    gchar             *operator_shown;    /* the text as the daemon gave it */
    GtkWidget         *operator_banner;
    GtkListBox        *operator_learned;

    GtkWidget         *activity_bar;

    /*
     * Stop, beside Send: kills the AI CLI carrying out the current turn
     * and everything it spawned, and leaves the agent up.  Shown only
     * while there is a turn to stop -- a control that is always there
     * and usually does nothing teaches people it does nothing.
     */
    GtkWidget         *stop_turn;

    /* The call button and the card of the call (gtk-call.c). */
    ClawtGtkCall      *call;

    /*
     * Remote view (gtk-view.c, docs/remote-view.org): the eye beside the
     * composer, its options, the banner above it and the entry card the
     * tone colour is painted on.  The host serves the calls.
     */
    ClawtViewHost     *view_host;
    GtkWidget         *view_toggle;
    GtkWidget         *view_drive;
    GtkWidget         *view_banner;
    GtkWidget         *view_entry_card;
    gulong             view_toggle_handler;
    GSource           *view_context_timer;
    gchar             *view_context_line;

    /*
     * Whether the selected agent declares `interrupt`, read from its own
     * row in the last listing.  Kept rather than re-derived, because the
     * other place that needs it -- a typing frame -- carries no caps,
     * and working them out there from the runtime type would be a second
     * answer to a question the daemon already answers.
     */
    gboolean           selected_can_interrupt;
    GtkSpinner        *activity_spinner;

    GtkWidget         *agent_menu;
    GSimpleActionGroup *agent_actions;

    /*
     * The Team submenu, and the fleet's teams as the sidebar last saw
     * them.
     *
     * Rebuilt on every right-click rather than asked for then: a menu
     * has to appear at once, and the sidebar was drawn from a team.list
     * a moment ago -- the same reason the lifecycle entries decide what
     * to grey out from the row rather than from the daemon.
     */
    GMenu             *agent_menu_teams;

    /*
     * Filled per right-click, like the Team submenu: an agent with no
     * machine gets an empty section, which draws as nothing at all.
     */
    GMenu             *agent_menu_computer;
    gboolean           menu_stop_removes;

    /*
     * The notice section at the top of the menu -- "Mark as read", "Mark
     * all as read" and "Mute notifications" / "Unmute" -- filled per
     * right-click like the two above, because the labels carry the
     * count and the mute state.
     *
     * `menu_agent` is the agent the right-click was on and every item in
     * the menu acts on it; `menu_read_room` is its conversation with the
     * operator.  Both copied off the row, which a refresh may free while
     * the menu is open.  The row is *not* selected: selecting opens the
     * conversation, opening it reads it, and a right-click that yanked
     * the operator into a chat -- and cleared the count "Mark as read"
     * was about to offer -- made the menu pointless.
     */
    GMenu             *agent_menu_read;
    gchar             *menu_read_room;
    gchar             *menu_agent;
    JsonNode          *teams_seen;

    guint              reload_timer;      /* a daemon.reloaded to act on */

    /*
     * The daemon to go to once nothing is waiting for the current one's
     * answer: connected already, and not this window's yet.
     */
    ClawtConnection   *switch_connection;
    ClawtClient       *switch_client;
    guint              switch_timer;      /* how long the old one may hold it */
    guint              switch_asked;      /* counts the daemons chosen */

    /* an integration's switch is being sent; the next waits its turn */
    gboolean           integration_switching;
    gboolean           refreshing[CLAWT_N_REFRESH];
    gboolean           refresh_again[CLAWT_N_REFRESH];

    gchar             *selected_agent;

    /*
     * The group room on screen, when the sidebar row that is selected is
     * a room rather than an agent.
     *
     * Distinct from selected_room, which is the transcript's own id
     * whatever kind of conversation it is, and from
     * selected_conversation, which is one of a *selected agent's* peer
     * exchanges and is read-only.  A group is neither: it is a
     * first-class entry in its own right and it is one you type into,
     * so reusing selected_conversation for it would make the composer
     * insensitive -- the read-only rule there is about posting into a
     * room the operator is not part of, which is the opposite of this.
     */
    gchar             *selected_room_entry;

    /*
     * Every conversation the sidebar draws a row for: each agent's room
     * with the operator, and each declared room.
     *
     * It is what makes an unread count clearable -- a number against a
     * room with no row can only ever climb, which is how peer traffic
     * and routine rooms used to inflate the Chat tab.  Rebuilt on every
     * fleet listing so a removed agent or room cannot leave one behind.
     */
    GHashTable        *sidebar_rooms;

    /*
     * Every declared room's members, keyed by room id, for the `@`
     * completion.
     *
     * Cached rather than asked for, because the completion is driven
     * from ::changed on the composer's buffer -- a request per
     * keystroke would be a synchronous IPC round trip per character,
     * on the thread drawing the window.
     *
     * Every room rather than the open one, because selecting a room
     * does not fetch a fleet listing: a roster filled only for the
     * selection would be filled on the listing *after* somebody opened
     * the room, so the completion did nothing until an unrelated event
     * arrived.  Rebuilt on every listing, so a member added or removed
     * reaches it without anybody reselecting anything.
     */
    GHashTable        *room_rosters;
    GHashTable        *room_file_agents;    /* room id -> whose exchange its files go in */
    GtkWidget         *attach_button;

    /*
     * Which row of the open completion list the keyboard is on, or -1
     * for none.
     *
     * Separate from the list's own selection because the two mean
     * different things: `::row-selected` is the accept, so moving the
     * selection with an arrow key would insert on every press.  -1 to
     * start, and that is load-bearing -- with a row highlighted from
     * the moment the list opens, Return would accept it, and typing
     * `/help` and pressing Return has always sent the message.
     */
    gint               completion_highlight;

    /*
     * Which room the transcript on screen actually is.
     *
     * Not derivable from selected_agent: a chat with an agent is the
     * direct room between the user and it, and the daemon owns how that
     * is named. Matching an incoming message on the sender instead is
     * what put an agent's reply to one of its peers in the user's chat.
     */
    gchar             *selected_room;

    /*
     * Which call to clawt_gtk_load_history() owns the view.
     *
     * The history request iterates the main context while it waits, so a
     * click can start a newer load inside an older one's wait.  The older
     * call's answer must then be discarded whole: writing any of it back
     * -- the room most of all -- filters the transcript on a conversation
     * the window is no longer showing.  Clicking a freshly created agent
     * and then back to the chief did exactly that: the chief's chat sat
     * on the new agent's room, every later message failed the room match,
     * and each counted as unread instead of appearing.
     */
    guint              history_generation;

    /*
     * How many history loads are waiting on the daemon right now.
     *
     * The recovery paths (a message that belongs on screen but fails the
     * room match, a re-click on the selected agent) re-run the load; this
     * is what stops them re-running it from inside its own wait, where
     * every event the iteration dispatches would nest another request.
     */
    guint              history_inflight;

    /*
     * Events that arrived between a conversation's messages and the rest
     * of what it is drawn from, in order; clawt_gtk_release_events()
     * handles them once it is on screen.
     */
    gboolean           events_held;
    GPtrArray         *held_events;         /* ClawtEvent */

    /*
     * Where the selected agent has a turn running: room id -> what the
     * activity line says for it ("" for a frame that names no room).
     */
    GHashTable        *typing_rooms;
    guint              typing_edges;    /* frames heard, for a listing */

    /* Which fill owns each menu; see clawt_gtk_fill_session_menu(). */
    guint              session_menu_generation;
    guint              conversation_menu_generation;

    /*
     * Which of the selected agent's conversations is on screen: NULL for
     * the operator's own, or a peer's id for one between two agents that
     * the operator can read but is not in.
     */
    gchar             *selected_conversation;

    /*
     * A named session of the selected agent, or NULL for its main dm.
     *
     * The room id is session:<agent>:<sid>. Send and history target that
     * room. Persona, memories, skills and tasks stay the agent's; only
     * this room's history and the libreclaw session key change.
     */
    gchar             *selected_session;

    /*
     * Fork from here (VENTURE #152).  appending_message_id is borrowed
     * for the length of one append: the id of the message being drawn,
     * so its row can be forked.  fork_popover is the one confirmation
     * popover, parented to the transcript's scroller rather than to a
     * row -- the transcript is rebuilt while it is open, and a popover
     * hanging off the list scrolls it when it takes the focus.
     */
    const gchar       *appending_message_id;
    /*
     * The same, for reactions (0.83.0): the `reactions` member of the
     * message being drawn, borrowed for one append, and the one emoji
     * chooser, parented to the transcript's scroller like the fork
     * popover and for the same reason.
     */
    JsonNode          *appending_reactions;
    GtkWidget         *react_chooser;
    GtkWidget         *fork_popover;
    gchar             *selected_session_sid;
    gchar             *selected_session_name;
    GtkWidget         *session_bar;
    GtkWidget         *session_button;
    GMenu             *session_menu;

    /*
     * A `--open` target that arrived before the daemon answered, opened
     * by reload_after_connect() once there is a fleet to check it
     * against (gtk-open.c).
     */
    gchar             *pending_open;
    GtkWidget         *conversation_bar;
    GtkWidget         *conversation_button;
    GMenu             *conversation_menu;

    /*
     * What arrived while you were looking somewhere else.
     *
     * Keyed by agent id rather than by room, because the client only
     * learns a room id for an agent it has already opened -- and the
     * agent this exists for is precisely the one nobody has opened.
     * `dm_rooms` maps the other way, from the room an event names to the
     * agent whose conversation it is, and is rebuilt from every fleet
     * listing: the daemon reports each agent's `dm_room` so no client
     * has to take "dm:a:b" apart.
     *
     * Session-scoped on purpose.  A count that survived a restart would
     * need a read position per agent that outlives the process, which is
     * a protocol question rather than a display one.  Everything here is
     * driven by one integer per agent, so that answer can change later
     * without any of this changing.
     */
    GHashTable        *unread;
    GHashTable        *dm_rooms;

    /*
     * When this window last connected, in microseconds.
     *
     * A client subscribes from cursor 0 and the daemon replays its
     * recent events, so the first thing a fresh window receives is
     * everything that has just happened -- messages the operator may
     * well have read in the last session.  Counting those would make a
     * window open already showing a number for a conversation nobody
     * has touched, and would make the count depend on whether the
     * replay happened to arrive before or after the first fleet
     * listing.  Replayed events keep their original timestamps, so this
     * is the whole of the test.
     */
    gint64             connected_at;

    /*
     * Where the current run of messages is up to.
     *
     * A run is consecutive messages from one sender, and it gets one
     * header rather than one per message: the header is what does most
     * of the work of making a conversation read as a conversation, and
     * a column of identical faces is noise rather than identity.  A run
     * ends at a different sender or at a day boundary -- not at a time
     * gap, which would be a fourth constant with nothing behind it and
     * would fire constantly on traffic that arrives in bursts.
     */
    gchar             *run_sender;
    gchar             *run_day;

    /*
     * The round of a group room the transcript last drew, so a divider
     * marks where each new one starts.  0 outside a round; reset with
     * the transcript.
     */
    guint              run_round;

    /*
     * The Flow view's own run state.  It draws through the same row
     * builder as the chat -- two builders for one kind of content is how
     * the two drifted into different renderings of the same messages --
     * but it is a different transcript, so it keeps its own place in the
     * run rather than sharing the chat's.
     */
    gchar             *flow_run_sender;
    gchar             *flow_run_day;

    /*
     * How the selected agent's face is drawn: its configured colour, and
     * whether `agent.avatar` has bytes worth asking for at all -- the
     * bytes themselves are never held here, only fetched and cached by
     * clawt_gtk_build_avatar() when a run header actually needs one.
     */
    gboolean           selected_has_avatar;
    gchar             *selected_color;

    /*
     * The notifications panel on the right, and its bell.
     *
     * Toasts answer something the operator just did; this is for what
     * arrives on its own -- a refused message, a failed download, an
     * agent erroring, a conversation waiting -- and would otherwise leave
     * no trace if nobody was looking.  `alerts_agent` narrows the panel
     * to one agent.
     */
    AdwOverlaySplitView  *alerts_split;
    GtkListBox           *alerts_list;
    GtkWidget            *alerts_badge;
    gchar                *alerts_agent;

    /*
     * The daemon's notification list (`notice.list`): the last reply,
     * which the panel and the bell are drawn from, and nothing else --
     * every read, dismissal and mute is the daemon's, so another client
     * changing it shows here on the next `notice.changed`.  `muted` is
     * the agents muted in it, as a set, which dims their sidebar pills
     * and takes them out of every total.  `notices_refresh` gathers a
     * burst of events into one request; `notice_menu` is the one popover
     * every row's right-click menu opens in.
     */
    JsonNode             *notices;
    GHashTable           *muted;
    GSource              *notices_refresh;
    GtkWidget            *notice_menu;

    /* The flow page: who has been talking to whom, and about what. */
    GtkListBox        *flow_list;
    GtkBox            *flow_transcript;
    GtkScrolledWindow *flow_scroll;
    GtkWidget         *flow_stack;
    GtkWidget         *flow_title;
    GtkWidget         *flow_subtitle;
    GtkWidget         *flow_include_user;
    gchar             *flow_room;
    guint              flow_generation;   /* moves with flow_room */
    ClawtGtkFollow     flow_follow;

    /*
     * Which messages of the open conversation are already drawn.
     *
     * Flow used to empty its transcript and redraw all two hundred
     * messages every time the fleet said anything, which is what put
     * the reader back at the top: a box that has just been refilled is
     * a box at offset zero.  Refreshing appends what is new instead,
     * keyed on the message id the daemon already sends, so the widgets
     * the reader is looking at are the same widgets afterwards and
     * nothing has to put the scroll position back.
     */
    GHashTable        *flow_shown;          /* gchar* id -> itself */

    /*
     * Which messages the transcript already has, by id.
     *
     * The daemon replays recent events to a client that has just
     * connected, so the ones already in the loaded history arrive a
     * second time as events. Without this every message sent before the
     * window opened was drawn twice.
     */
    GHashTable        *shown;

    /*
     * What was typed but not sent, per agent.
     *
     * Clicking another agent to check something and coming back to find
     * your half-written message gone is the sort of small loss that
     * makes a client feel careless.
     */
    GHashTable        *drafts;

    /*
     * Files and images queued to go with the next message, and the
     * strip that shows them. Held client-side until send: an attachment
     * on a message that is never sent should not leave anything in the
     * agent's exchange directory.
     */
    GPtrArray         *pending;      /* Attachment* */
    /*
     * And the ones a refused message gave back while somebody else was on
     * screen: the composer they came from has them again when it is next
     * opened.  Keyed as the drafts are.
     */
    GHashTable        *returned;     /* label -> GPtrArray of Attachment* */
    gboolean           sending;      /* the composer's message is going */
    GtkWidget         *attachments;  /* the strip above the entry */
    /*
     * The command list is a revealer above the entry, not a popover.
     *
     * A popover has to be parented to a widget, which makes it that
     * widget's child; parented to the GtkEntry it belongs to, the
     * window stopped mapping entirely -- it ran, its main loop turned,
     * and nothing ever appeared. A revealer is an ordinary child of the
     * page's box and cannot do that.
     */
    GtkWidget         *command_revealer;
    GtkListBox        *command_list;

    /*
     * The skills page, and the agent's own `/` commands.
     *
     * The commands are cached for as long as the line stays a command
     * rather than asked per keystroke: the answer cannot change between
     * two characters, and a round trip per key makes typing feel like
     * the daemon is struggling.
     */
    GtkWidget         *skill_box;
    JsonNode          *slash_commands;
};

/*
 * Where a message is being drawn, and where that view is up to.
 *
 * There were two row builders -- the chat's and the Flow tab's -- and
 * they had drifted into visibly different renderings of the same
 * content: one with runs, avatars, day dividers and a measure, the other
 * a flat list of captions.  A reader moving between them saw two
 * conventions for one kind of thing.
 *
 * Fixed by deleting one of them rather than by teaching the second the
 * same tricks, because that is the only version that cannot drift again.
 * What differs between the two views is exactly this struct: which box,
 * whose run state, and how the other party is drawn.
 */
typedef struct {
    GtkBox       *into;
    gchar       **run_sender;   /* the view's own place in the run */
    gchar       **run_day;
    const gchar  *agent_id;     /* NULL derives a face from the name alone */
    gboolean      has_avatar;   /* whether agent_id has bytes worth asking for */
    const gchar  *color;
    /*
     * The agent whose conversation this is, for clawt_chat_should_fold().
     * NULL -- a group room, the Flow tab -- folds nothing.  Last, so the
     * views that leave it out are zero-filled to NULL.
     */
    const gchar  *fold_viewer;
    const guint  *generation;   /* moves when the view is taken over */
} TranscriptView;

/*
 * One file queued to go with the next message.
 *
 * The bytes are held here rather than written straight into the agent's
 * exchange directory, because a message that is composed and then
 * abandoned should not leave anything behind for the agent to find.
 */
typedef struct {
    gchar  *name;
    GBytes *bytes;
} Attachment;

/* ── Defined in clawt-window.c: the window itself ────────────────── */

const gchar *
clawt_gtk_answer_of(GtkWidget *row);

/**
 * clawt_gtk_toast_saved_before:
 * @self: the window
 * @saved: (element-type utf8): the fields saved before a refusal
 *
 * Says which fields a dialog had saved when one was refused; nothing when
 * there were none.
 */
void
clawt_gtk_toast_saved_before(ClawtWindow *self, GPtrArray *saved);

GtkWidget *
clawt_gtk_badge(const gchar *text, const gchar *css_class, const gchar *tooltip);

/*
 * A hint under a row, dispatching on what kind of row it is.  Casting
 * an AdwEntryRow or an AdwExpanderRow to AdwActionRow compiles and does
 * nothing, which is how twenty explanatory lines went missing.
 */
void
clawt_gtk_set_row_hint(GtkWidget *row, const gchar *hint);

/*
 * The libadwaita style class for a tone from clawt_task_state_tone().
 */
const gchar *
clawt_gtk_tone_class(const gchar *tone);

gchar *
clawt_gtk_chooser_model(ModelChooser *chooser);

const gchar *
clawt_gtk_chooser_provider_id(ModelChooser *chooser);

void
clawt_gtk_clear_box(GtkBox *box);

void
clawt_gtk_clear_list(GtkListBox *list);

/*
 * What a person has put into a list that is about to be rebuilt
 * (VENTURE #797): the text of every keyed editable, which keyed
 * expanders are open, and which keyed editable holds the keyboard.  A
 * rebuild on every event took a half-typed steer or answer with the row,
 * and collapsed the card it was in; the lrg client keeps its widgets and
 * the web one pauses while focused.  Here the list is rebuilt and what
 * was in it put back.
 */
typedef struct _ClawtGtkDrafts ClawtGtkDrafts;

/* Marks an editable or an expander row as one whose state a rebuild keeps. */
void
clawt_gtk_draft_key(GtkWidget *widget, const gchar *key);

/* Reads the drafts out of @root; free with clawt_gtk_drafts_free(). */
ClawtGtkDrafts *
clawt_gtk_drafts_capture(GtkWidget *root);

/* Puts them back into the rebuilt @root, focus and cursor included. */
void
clawt_gtk_drafts_restore(ClawtGtkDrafts *drafts, GtkWidget *root);

void
clawt_gtk_drafts_free(ClawtGtkDrafts *drafts);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtGtkDrafts, clawt_gtk_drafts_free)

void
clawt_gtk_disk_chooser_build(ImageChooser *chooser, ClawtWindow *window,
                             GtkWidget *group, const gchar *want);

gchar *
clawt_gtk_disk_chooser_value(ImageChooser *chooser);

void
clawt_gtk_image_chooser_build(ImageChooser *chooser, ClawtWindow *window,
                              GtkWidget *group, const gchar *want);

gchar *
clawt_gtk_image_chooser_value(ImageChooser *chooser);

void
clawt_gtk_model_chooser_build(ModelChooser *chooser, ClawtWindow *window,
                              GtkWidget *group, const gchar *want_provider,
                              const gchar *want_model);

void
clawt_gtk_model_chooser_build_from(ModelChooser *chooser, ClawtWindow *window,
                                   GtkWidget *container, JsonNode *catalog,
                                   const gchar *want_provider,
                                   const gchar *want_model);

void
clawt_gtk_on_new_agent(GtkButton *button, gpointer user_data);

gboolean
clawt_gtk_refresh_enter(ClawtWindow *self, ClawtRefreshKind kind);

gboolean
clawt_gtk_refresh_repeat(ClawtWindow *self, ClawtRefreshKind kind);

void
clawt_gtk_refresh_selected(ClawtWindow *self);

GtkWidget *
clawt_gtk_row_opens_something(GtkWidget *row);

void
clawt_gtk_select_agent(ClawtWindow *self, const gchar *agent_id);

/*
 * Opens a group room, which is a sidebar entry in its own right rather
 * than one of a selected agent's conversations.
 *
 * A sibling of clawt_gtk_select_agent() rather than an argument to it:
 * that one assumes an agent throughout -- the draft it saves, the
 * avatar it caches, the stop-turn button it syncs -- and a room has
 * none of those.
 */
void
clawt_gtk_select_room(ClawtWindow *self, const gchar *room_id);

/*
 * The New room dialog: an id, an optional name, and which agents are in
 * it.  Refuses fewer than two, because a room with one member is the
 * conversation somebody already has with it.
 */
void
clawt_gtk_on_new_room(GtkButton *button, gpointer user_data);

/*
 * Composer text that has not been sent, in the client's own config
 * beside connections.yaml.  A half-typed message belongs to the person
 * rather than to the fleet, and a laptop reaching a workstation may have
 * no fleet at all -- so it never goes near clawtilla.yaml.
 */
void
clawt_gtk_persist_draft(ClawtWindow *self, const gchar *agent_id,
                        const gchar *text);

gchar *
clawt_gtk_stored_draft(ClawtWindow *self, const gchar *agent_id);

/*
 * Records one room's roster for the `@` completion.
 *
 * Takes the `members` array straight off a `room.list` entry.  The
 * table is emptied at the start of each listing rather than merged
 * into, so a room that has been removed -- or a member who has left --
 * cannot leave a name behind: completing it would write an `@name` that
 * reaches nobody, and nothing about the reply would say so.
 */
void
clawt_gtk_note_room_members(ClawtWindow *self, const gchar *room_id,
                            JsonNode *members);
void
clawt_gtk_note_room_mention_names(ClawtWindow *self, const gchar *room_id,
                                  JsonNode *names);

/*
 * Forgets every roster.  Called at the start of a fleet listing.
 */
void
clawt_gtk_forget_room_members(ClawtWindow *self);

void
clawt_gtk_set_row_text(GtkWidget *row, const gchar *title, const gchar *subtitle);
void
clawt_gtk_group_set_title(GtkWidget *group, const gchar *title);
void
clawt_gtk_group_set_description(GtkWidget *group, const gchar *description);
GtkWidget *
clawt_gtk_banner_new(const gchar *text);

/* ── Defined in gtk-chat.c: the chat page ────────────────────────── */

gboolean
clawt_gtk_already_shown(ClawtWindow *self, const gchar *id);

void
clawt_gtk_append_message(ClawtWindow *self, const gchar *sender, const gchar *body,
                         gboolean from_user, gint64 ts);

gboolean
clawt_gtk_append_message_to(ClawtWindow *self, const TranscriptView *view,
                            const gchar *sender, const gchar *body, gboolean from_user,
                            gint64 ts, const gchar *task, gint64 depth,
                            gboolean acknowledged, gint64 merged,
                            gint64 consult, gboolean interrupted,
                            const gchar *steered);

gboolean
clawt_gtk_append_message_marked(ClawtWindow *self, const gchar *sender,
                                const gchar *body, gboolean from_user,
                                gint64 ts, gboolean acknowledged,
                                gint64 merged, gint64 consult,
                                gboolean interrupted, const gchar *steered);

void
clawt_gtk_append_round_marks(ClawtWindow *self, gint64 round,
                             const gchar *skipped, const gchar *skip_reason,
                             gboolean before);

void
clawt_gtk_mark_crosstalk(ClawtWindow *self, const gchar *rooms,
                         const gchar *answer_from);

/* The quiet line under what a turn that asked a teammate ended with. */
void
clawt_gtk_mark_waiting(ClawtWindow *self, const gchar *waiting_on);

void
clawt_gtk_append_change_note(ClawtWindow *self, const gchar *change,
                             const gchar *body);
void
clawt_gtk_mark_delivery(ClawtWindow *self, const gchar *state, const gchar *detail);

void
clawt_gtk_attachment_free(Attachment *attachment);

GtkWidget *
clawt_gtk_build_chat_page(ClawtWindow *self);

gint
clawt_gtk_chat_measure(ClawtWindow *self);

void
clawt_gtk_entry_set_text(ClawtWindow *self, const gchar *text);

gchar *
clawt_gtk_entry_text(ClawtWindow *self);

void
clawt_gtk_fill_conversation_menu(ClawtWindow *self);

/* The named-session switcher. Visible whenever an agent is selected. */
void
clawt_gtk_fill_session_menu(ClawtWindow *self);

/*
 * The room the selected conversation forks from -- a session, or the
 * operator's main room with the selected agent -- or NULL when it is a
 * group room or two agents' conversation (VENTURE #152).
 */
gchar *
clawt_gtk_fork_room(ClawtWindow *self);

/* Offers "Fork from here" for @row, which carries message-id and room. */
void
clawt_gtk_fork_popup(ClawtWindow *self, GtkWidget *row);

void
clawt_gtk_clear_session(ClawtWindow *self);

void
clawt_gtk_on_session_chosen(GSimpleAction *action, GVariant *parameter,
                            gpointer user_data);

void
clawt_gtk_on_session_switch(GSimpleAction *action, GVariant *parameter,
                            gpointer user_data);

void
clawt_gtk_on_session_event(ClawtWindow *self, ClawtEvent *event);

void
clawt_gtk_on_session_new(GSimpleAction *action, GVariant *parameter,
                         gpointer user_data);

void
clawt_gtk_on_session_rename(GSimpleAction *action, GVariant *parameter,
                            gpointer user_data);

void
clawt_gtk_on_session_archive(GSimpleAction *action, GVariant *parameter,
                             gpointer user_data);

void
clawt_gtk_on_session_delete(GSimpleAction *action, GVariant *parameter,
                            gpointer user_data);

void
clawt_gtk_follow_viewport_width(ClawtWindow *self, GtkWidget *scroll);

void
clawt_gtk_load_history(ClawtWindow *self);

/* The Files dialog: every file the conversation on screen carried. */
void
clawt_gtk_show_conversation_files(ClawtWindow *self);

/* A click on the sidebar's selected row, which ::row-selected misses. */
void
clawt_gtk_on_sidebar_pressed(GtkGestureClick *gesture, gint n_press,
                             gdouble x, gdouble y, gpointer user_data);

/* Re-clicking the selected agent: its own conversation, count cleared. */
void
clawt_gtk_reopen_agent(ClawtWindow *self);

void
clawt_gtk_note_arrival(ClawtWindow *self);

void
clawt_gtk_on_conversation_chosen(GSimpleAction *action, GVariant *parameter,
                                 gpointer user_data);

/*
 * Hold the fleet, and take the hold off.  See gtk-hold.c.
 */
void
clawt_gtk_on_pause_fleet(GSimpleAction *action, GVariant *parameter,
                         gpointer user_data);

void
clawt_gtk_on_resume_fleet(GSimpleAction *action, GVariant *parameter,
                          gpointer user_data);

void
clawt_gtk_push_chat_measure(ClawtWindow *self);

void
clawt_gtk_queue_chat_measure(ClawtWindow *self);

void
clawt_gtk_cancel_chat_measure(ClawtWindow *self);

void
clawt_gtk_queue_scroll(ClawtWindow *self);

void
clawt_gtk_reset_transcript(ClawtWindow *self);

void
clawt_gtk_set_activity(ClawtWindow *self, const gchar *text);

/**
 * clawt_gtk_steps_add:
 * @self: the window
 * @step: one step of the shown room's running turn
 *
 * Adds @step to the live block at the end of the transcript.
 */
void clawt_gtk_steps_add(ClawtWindow *self, ClawtTurnStep *step);

/**
 * clawt_gtk_steps_clear:
 * @self: the window
 *
 * Drops the live block and everything in it.  For a transcript being
 * rebuilt -- not for a turn ending, which is clawt_gtk_steps_seal().
 */
void clawt_gtk_steps_clear(ClawtWindow *self);

/**
 * clawt_gtk_steps_seal:
 * @self: the window
 *
 * Ends the live block without removing it: the steps stay in the
 * transcript where they happened and the next turn starts a new one.
 *
 * The steps of a turn are how its answer came about, so deleting them
 * when the answer arrives takes away the working and leaves the
 * conclusion -- and reads as text disappearing from a conversation
 * somebody is looking at, which is what it is.
 */
void clawt_gtk_steps_seal(ClawtWindow *self);

/**
 * clawt_gtk_steps_append_sealed:
 * @self: the window
 * @steps: (element-type ClawtTurnStep): the steps to draw
 * @from: first index
 * @end: one past the last index
 *
 * Draws steps [@from, @end) as a finished block at the end of the
 * transcript.  Used while rebuilding a conversation from history,
 * where every step already happened.
 */
void clawt_gtk_steps_append_sealed(ClawtWindow *self, GPtrArray *steps,
                                   guint from, guint end);

/**
 * clawt_gtk_steps_fetch:
 * @self: the window
 *
 * Asks the daemon for the shown room's steps, oldest first.
 *
 * Returns them rather than storing them, because the request iterates
 * the main context and anything it wrote to shared state could be
 * interleaved with an event that arrived during the wait.
 *
 * Returns: (transfer full) (element-type ClawtTurnStep): the steps,
 *   empty when the room has none -- which is not an error
 */
GPtrArray *clawt_gtk_steps_fetch(ClawtWindow *self);

/* gtk-inline-decisions.c */

/**
 * clawt_gtk_inline_decisions_fetch:
 * @self: the window
 *
 * Asks the daemon for every decision asked from the shown room, oldest
 * first, in any state.  Returned rather than stored, for the reason
 * clawt_gtk_steps_fetch() gives.
 *
 * Returns: (transfer full) (element-type ClawtDecision): the decisions
 */
GPtrArray *clawt_gtk_inline_decisions_fetch(ClawtWindow *self);

/**
 * clawt_gtk_inline_decision_append:
 * @self: the window
 * @decision: (transfer none): one decision asked from the shown room
 *
 * Draws @decision as a card in the transcript -- before the live step
 * block, if a turn is running -- unless it is already drawn.
 */
void clawt_gtk_inline_decision_append(ClawtWindow   *self,
                                      ClawtDecision *decision);

/**
 * clawt_gtk_inline_decisions_on_event:
 * @self: the window
 * @event: a `decision.*` event
 *
 * Keeps the inline view in step with the record: a decision asked from
 * the shown room is drawn, a settled one redrawn with how it ended, a
 * deleted one taken out.  Events about other rooms change nothing.
 */
void clawt_gtk_inline_decisions_on_event(ClawtWindow *self,
                                         ClawtEvent  *event);

/* The cards of a daemon the window has left, whose dialogs are closed. */
void clawt_gtk_verify_prompts_forget(ClawtWindow *self);

/**
 * clawt_gtk_verify_prompt_open:
 * @self: the window
 * @prompt: a Matrix verification card
 *
 * Opens the verification dialog for @prompt: the emoji, the numbers and
 * the answers it offers (gtk-verify-prompt.c, VENTURE #716).
 */
void clawt_gtk_verify_prompt_open(ClawtWindow       *self,
                                  ClawtVerifyPrompt *prompt);

/**
 * clawt_gtk_verify_prompt_on_event:
 * @self: the window
 * @event: a `decision.*` event
 *
 * Follows Matrix verification cards with their dialogs: opened, redrawn
 * and closed with how they ended.  Asynchronous throughout.
 */
void clawt_gtk_verify_prompt_on_event(ClawtWindow *self,
                                      ClawtEvent  *event);

void
clawt_gtk_set_following(ClawtWindow *self, gboolean following);

/* gtk-follow.c */
void
clawt_gtk_follow_attach(ClawtGtkFollow    *follow,
                        ClawtWindow       *window,
                        GtkScrolledWindow *scroll,
                        void             (*armed)(ClawtWindow *self));

void
clawt_gtk_follow_set(ClawtGtkFollow *follow, gboolean following);

gboolean
clawt_gtk_follow_active(const ClawtGtkFollow *follow);

void
clawt_gtk_follow_queue(ClawtGtkFollow *follow);

void
clawt_gtk_sync_stop_turn(ClawtWindow *self, gboolean busy);

/* ── Defined in gtk-computer.c: the computer page ────────────────── */

GtkWidget *
clawt_gtk_build_computer_page(ClawtWindow *self);

void
clawt_gtk_refresh_computer(ClawtWindow *self, JsonObject *agent);

void
clawt_gtk_refresh_screen(ClawtWindow *self);

/* gtk-browser.c */
GtkWidget *clawt_gtk_build_browser_view(ClawtWindow *self);
void       clawt_gtk_browser_set_agent(ClawtWindow *self, JsonObject *agent);
void       clawt_gtk_browser_set_showing(ClawtWindow *self, gboolean showing);
/* Takes down everything the view holds about its agent. */
void       clawt_gtk_browser_forget(ClawtWindow *self);

void
clawt_gtk_refresh_computer_mounts(ClawtWindow *self);

void
clawt_gtk_refresh_exchange(ClawtWindow *self);

void
clawt_gtk_stop_watching_screen(ClawtWindow *self);

/*
 * Nobody's computer is on the page: the watch on the screen ends, on the
 * daemon it was asked of, and what was typed, printed or pictured goes.
 */
void
clawt_gtk_computer_forget(ClawtWindow *self);

/* ── Defined in gtk-decisions.c: the decisions page ──────────────── */

GtkWidget *
clawt_gtk_build_decision_page(ClawtWindow *self);

/**
 * clawt_gtk_build_recall_page:
 * @self: the window
 *
 * The memory page: fleet-wide transcript search and the operator model.
 *
 * Returns: (transfer none): the page
 */
GtkWidget *
clawt_gtk_build_recall_page(ClawtWindow *self);

/**
 * clawt_gtk_refresh_recall:
 * @self: the window
 *
 * Re-runs the recall query in the search box.
 */
void
clawt_gtk_refresh_recall(ClawtWindow *self);

/**
 * clawt_gtk_refresh_operator:
 * @self: the window
 *
 * Re-reads the operator profile, both halves.
 */
void
clawt_gtk_refresh_operator(ClawtWindow *self);

/* Empties the profile's editor, with whatever was typed in it. */
void
clawt_gtk_operator_forget(ClawtWindow *self);

/* Whether a profile has been typed there and not saved. */
gboolean
clawt_gtk_operator_is_edited(ClawtWindow *self);

void
clawt_gtk_refresh_decisions(ClawtWindow *self);

/* ── Defined in gtk-activity.c: the activity page ────────────────── */

GtkWidget *
clawt_gtk_build_activity_page(ClawtWindow *self);

void
clawt_gtk_refresh_activity(ClawtWindow *self);

/* ── Defined in gtk-fleet.c: what each agent costs, and the idle ── */

GtkWidget *
clawt_gtk_build_fleet_page(ClawtWindow *self);

void
clawt_gtk_refresh_fleet(ClawtWindow *self);

/* ── Defined in gtk-spend.c: the Spend page's charts ───────────────── */

GtkWidget *
clawt_gtk_build_spend_page(ClawtWindow *self);

/* Two usage.ledger reads and agent.list, drawn through the chart model. */
void
clawt_gtk_refresh_spend(ClawtWindow *self);

/*
 * turn.cost, usage.* and spending.* while the page is shown: one re-read
 * once the burst settles.  Every other event is ignored.
 */
void
clawt_gtk_spend_on_event(ClawtWindow *self, ClawtEvent *event);

/* ── Defined in gtk-schedule.c: Day / Week / Month / Upcoming ───── */

GtkWidget *
clawt_gtk_build_schedule_page(ClawtWindow *self);

void
clawt_gtk_refresh_schedule(ClawtWindow *self);

gboolean
clawt_gtk_schedule_shows_task(ClawtWindow *self, const gchar *task_id);

/* ── Defined in gtk-rehearsals.c: runs against throwaway copies (#148) ─ */

GtkWidget *
clawt_gtk_build_rehearsals_page(ClawtWindow *self);

/*
 * What these three pages read from a daemon the window has left: ids,
 * filters, and the rows drawn from them.
 */
void
clawt_gtk_rehearsals_forget(ClawtWindow *self);

void
clawt_gtk_schedule_forget(ClawtWindow *self);

/*
 * The configuration was read again, so there may be other agents and teams
 * to filter by.
 */
void
clawt_gtk_schedule_on_reload(ClawtWindow *self);

void
clawt_gtk_board_on_reload(ClawtWindow *self);

void
clawt_gtk_board_forget(ClawtWindow *self);

void
clawt_gtk_refresh_rehearsals(ClawtWindow *self);

/*
 * Sends rehearsal.start with @payload (transfer full), toasts the new
 * rehearsal's id and opens the Rehearsals page on it.  Every Rehearse
 * action -- a routine's, a trigger's, a task's, the form's -- goes
 * through here.  Returns %TRUE when the daemon started it.
 */
gboolean
clawt_gtk_rehearsal_start(ClawtWindow *self, JsonNode *payload);

/* The Rehearse form; @agent_id (nullable) is chosen at first. */
void
clawt_gtk_open_rehearse_form(ClawtWindow *self, const gchar *agent_id);

/*
 * The Fleet page's plan allowances.  @ask has the daemon read the logins
 * again behind its reply; the usage.providers_changed that follows is
 * answered with @ask FALSE, or a login that keeps failing would loop.
 */
void
clawt_gtk_refresh_limits(ClawtWindow *self, gboolean ask);

/* ── Defined in gtk-grok.c: the Grok bots and their jobs ─────────── */

GtkWidget *
clawt_gtk_build_grok_page(ClawtWindow *self);

GtkWidget *
clawt_gtk_build_office_page(ClawtWindow *self);

void
clawt_gtk_refresh_office(ClawtWindow *self);

/*
 * The drawn office in the Office page's slot (gtk-office-view.c):
 * clawtilla-office run as a child that streams frames over a socketpair,
 * or a line saying how to build it.  The child runs only while the
 * office is on (set_enabled, from each snapshot) and the slot is mapped
 * (the Office page is on screen) or the drawing is popped out; attach
 * builds the slot once, set_participants fills the Follow picker from
 * each snapshot, detach stops the child, dispose closes a popped-out
 * window, stops the child and lets the state go with the window.
 */
void
clawt_gtk_office_view_attach(ClawtWindow *self);

void
clawt_gtk_office_view_set_enabled(ClawtWindow *self, gboolean enabled);

void
clawt_gtk_office_view_set_participants(ClawtWindow *self, JsonArray *participants);

void
clawt_gtk_office_view_detach(ClawtWindow *self);

void
clawt_gtk_office_view_dispose(ClawtWindow *self);

/*
 * Open office: clawtilla-office started as a window of its own, on this
 * window's active connection, in @mode -- never waited for, a failure a
 * toast, and which daemon it was handed logged and toasted (never the
 * token).  clawt_gtk_on_open_office() is win.open-office, whose string
 * parameter is "2d" or "3d".
 */
void
clawt_gtk_office_open_window(ClawtWindow *self, ClawtOfficeViewMode mode);

void
clawt_gtk_on_open_office(GSimpleAction *action, GVariant *parameter, gpointer user_data);

void
clawt_gtk_refresh_grok(ClawtWindow *self);

/*
 * Just the number on the tab, unless the page is showing -- then the
 * whole page, since it carries the same count.
 */
void
clawt_gtk_refresh_grok_badge(ClawtWindow *self);

/* ── Defined in gtk-flow.c: the flow page ────────────────────────── */

GtkWidget *
clawt_gtk_build_flow_page(ClawtWindow *self);

void
clawt_gtk_on_flow_task_clicked(GtkButton *button, gpointer user_data);

void
clawt_gtk_refresh_flow(ClawtWindow *self);

void
clawt_gtk_open_flow_room(ClawtWindow *self, const gchar *room_id);

/* Attach is offered where a file has one agent to go to; gtk-chat.c. */
void
clawt_gtk_sync_attach(ClawtWindow *self);

/* A turn of the selected agent began, or ended (@doing %NULL), in @room. */
void
clawt_gtk_note_typing(ClawtWindow *self, const gchar *room,
                      const gchar *doing);

/* Handles what arrived while a conversation was being drawn, in order. */
void
clawt_gtk_release_events(ClawtWindow *self);

/*
 * Keeps @text as the draft to @id on @connection, for a conversation that
 * may no longer be on screen, or a window that has closed.  %TRUE when it
 * is on screen, and @text belongs in the composer.
 */
gboolean
clawt_gtk_keep_draft(ClawtWindow *self, const gchar *connection,
                     const gchar *id, const gchar *text);

/* Empties the composer's queue of files. */
void
clawt_gtk_drop_attachments(ClawtWindow *self);

/* Takes the composer's files out of it, to wait for @id to be opened again. */
void
clawt_gtk_keep_attachments(ClawtWindow *self, const gchar *id);

/* Puts back the files that wait for @id, if any. */
void
clawt_gtk_reclaim_attachments(ClawtWindow *self, const gchar *id);

/* ── Defined in clawt-gtk-util.c: waiting for an answer ──────────── */

/*
 * Around anything that iterates the main loop until @client's daemon
 * answers.
 *
 * Everything else goes on meanwhile, closing the window included, and
 * the code that asked still holds the window -- so a window closed
 * inside a wait is hidden at once and destroyed when the last wait has
 * returned (clawt_window_close_request()).
 */
void
clawt_gtk_wait_begin(ClawtClient *client);

void
clawt_gtk_wait_end(ClawtClient *client);

/* Whether anything is waiting at all: no window may be destroyed. */
gboolean
clawt_gtk_is_waiting(void);

/* Whether anything waits for @client: a window on it may not leave it. */
gboolean
clawt_gtk_client_is_waiting(ClawtClient *client);

/*
 * Where the person was when they pressed something: the daemon, the agent
 * or group, the session or conversation, and the page.
 *
 * Every request here lets the window go on, so by its answer all of them
 * may be somebody else's.  A handler takes one of these first, names its
 * target from it in every request, and asks whether it still holds before
 * it draws or opens anything (VENTURE #1034).
 * tools/clawt-gtk-selection.sh refuses the selection read after a wait.
 */
typedef struct {
    ClawtClient *client;        /* owned */
    gchar       *agent;
    gchar       *room_entry;
    gchar       *session;       /* its room */
    gchar       *sid;
    gchar       *session_name;
    gchar       *conversation;
    ClawtPage    page;
} ClawtGtkPlace;

ClawtGtkPlace *
clawt_gtk_place_new(ClawtWindow *self);

void
clawt_gtk_place_free(ClawtGtkPlace *place);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtGtkPlace, clawt_gtk_place_free)

/* The same daemon and the same agent or group, whichever session. */
gboolean
clawt_gtk_place_agent_holds(const ClawtGtkPlace *place, ClawtWindow *self);

/* And the same session or conversation: the transcript is still theirs. */
gboolean
clawt_gtk_place_holds(const ClawtGtkPlace *place, ClawtWindow *self);

/* And the same page on screen. */
gboolean
clawt_gtk_place_page_holds(const ClawtGtkPlace *place, ClawtWindow *self);

/*
 * A dialog that is about this machine, not about the daemon it is on:
 * the only kind that stays open when the window goes to another one.
 */
void
clawt_gtk_dialog_outlives_daemon(AdwDialog *dialog);

/*
 * clawt_client_request() inside such a pair.  The one spelling of a
 * synchronous request in this client: clawt_window_request() is it with
 * the failure toasted.
 */
JsonNode *
clawt_gtk_request(ClawtClient *client, const gchar *kind, JsonNode *payload,
                  GError **error);

/*
 * Every dialog here is presented and closed through these two: one
 * closed during a wait stays alive until the wait is over, and closing
 * one the person has already closed does nothing.
 */
void
clawt_gtk_present_dialog(AdwDialog *dialog, GtkWidget *parent);

void
clawt_gtk_close_dialog(AdwDialog *dialog);

/*
 * What had to wait for a wait to end: windows closed during one, and
 * windows going to another daemon.  Looks from an idle whether either can
 * be done now.
 */
void
clawt_window_close_waiting(void);

/* Closed by the person, and only still here because of a wait. */
gboolean
clawt_window_is_closing(ClawtWindow *self);

/* The window somebody last used, or NULL; never one that is closing. */
ClawtWindow *
clawt_window_get_active(GtkApplication *app);

/* ── Defined in gtk-inspector.c: the inspector page ──────────────── */

/*
 * The agent the Agent page on screen was drawn for, which its controls
 * act on; NULL when nothing is drawn.  Belongs to the page: copy it
 * before a request.
 */
const gchar *
clawt_gtk_inspector_agent(ClawtWindow *self);

/* Empties the Agent page: what it showed has gone, or is not known. */
void
clawt_gtk_inspector_forget(ClawtWindow *self);

/* Drops the integration switches flipped and not sent: a new daemon only. */
void
clawt_gtk_inspector_forget_switches(ClawtWindow *self);

/* Whether something on the Agent page was changed and not saved. */
gboolean
clawt_gtk_inspector_is_edited(ClawtWindow *self);

void
clawt_gtk_agent_action_for(ClawtWindow *self, const gchar *agent_id,
                           const gchar *kind);

gboolean
clawt_gtk_apply_setting_for(ClawtWindow *self, const gchar *agent_id,
                            const gchar *key, const gchar *value,
                            gboolean *restart_required);

/* For the window's finalize; takes NULL. */
void
clawt_gtk_inspector_page_unref(gpointer data);

void
clawt_gtk_build_inspector(ClawtWindow *self, JsonObject *agent, JsonObject *payload);

GtkWidget *
clawt_gtk_build_inspector_page(ClawtWindow *self);

/*
 * Refills the selected agent's "Waiting for" list, if the inspector is
 * showing one.  Called for every `wait.*` event.
 */
void
clawt_gtk_refresh_waits(ClawtWindow *self);

/*
 * The inspector's Memory review group (gtk-review.c): built into the
 * inspector, and refilled for every `memory.changed` about the selected
 * agent.
 */
void
clawt_gtk_build_memory_review(ClawtWindow *self);

void
clawt_gtk_refresh_memory_review(ClawtWindow *self);

/*
 * The review's proposals under it, refilled with the Memory review.
 */
void
clawt_gtk_build_memory_proposals(ClawtWindow *self);

/*
 * The Activity page's Issues (gtk-issues.c): built under the running
 * turns, read when the page is shown and on `sentinel.finished`.
 */
void
clawt_gtk_build_issues(ClawtWindow *self, GtkBox *column);

void
clawt_gtk_refresh_issues(ClawtWindow *self);

/*
 * The chat's first-reply rescue (gtk-rescue.c): the card, built into the
 * composer cluster, and re-read on `turn.no_reply*` and agent switches.
 */
GtkWidget *
clawt_gtk_build_rescue(ClawtWindow *self);

void
clawt_gtk_refresh_rescue(ClawtWindow *self);

/* Takes the card down: the conversation it was about has been left. */
void
clawt_gtk_clear_rescue(ClawtWindow *self);

/*
 * The Screen view's saved steps (gtk-steps.c): built under the screen,
 * re-read with the computer page and on `steps.*` events.
 */
GtkWidget *
clawt_gtk_build_saved_steps(ClawtWindow *self);

void
clawt_gtk_refresh_saved_steps(ClawtWindow *self);

ClawtComputerType
clawt_gtk_computer_type_from_nick(const gchar *nick);

const gchar *
clawt_gtk_computer_type_nick_at(guint selected);

const gchar *const *
clawt_gtk_computer_type_nicks(void);

void
clawt_gtk_delete_agent(ClawtWindow *self, const gchar *agent_id);

/*
 * The inspector's fallback editor, freed: from dispose, and before the
 * inspector is drawn again.
 */
void
clawt_gtk_fallback_editor_clear(ClawtWindow *self);

/*
 * The sidebar's listing of the selected agent, applied to the
 * inspector's "On fallback" row in place -- an event never rebuilds the
 * page somebody may be editing.
 */
void
clawt_gtk_inspector_sync_failover(ClawtWindow *self, JsonObject *agent);

/*
 * The badge for an agent the listing says is on a fallback, or NULL.
 */
GtkWidget *
clawt_gtk_failover_badge(JsonObject *agent, gboolean brief);

const gchar *
clawt_gtk_editor_command(void);

void
clawt_gtk_open_path_in_editor(ClawtWindow *self, const gchar *path, const gchar *name);

void
clawt_gtk_schema_row_free(gpointer data);

/* ── Defined in gtk-mailbox.c: the mailbox page ──────────────────── */

GtkWidget *
clawt_gtk_build_mailbox_page(ClawtWindow *self);

void
clawt_gtk_refresh_mailbox(ClawtWindow *self);

/* Empties the mailbox page: nobody's is on it. */
void
clawt_gtk_mailbox_forget(ClawtWindow *self);

/* ── Defined in gtk-prefs-appearance.c: appearance ───────────────── */

void
clawt_gtk_apply_appearance(ClawtAppearance *appearance);

/* Debounced write of the window's appearance, off the UI thread. */
void
clawt_gtk_appearance_save_soon(ClawtWindow *self);

void
clawt_gtk_apply_window_buttons(GdkDisplay *display, ClawtWindowButtons buttons);

GtkWidget *
clawt_gtk_build_appearance_page(ClawtWindow *self);

/* gtk-point.c: Point and Chat (docs/point.org).  _install adds the
   app.point action and holds the client; _bind_key asks the
   GlobalShortcuts portal for the key, once; _open captures what is
   under the pointer and opens the bubble; _add_prefs puts the settings
   group on a page. */
void clawt_gtk_point_install(GtkApplication *app, ClawtClient *client);
/* Closes @client's connection unless a window or a bubble is on it. */
void clawt_gtk_client_release(GtkApplication *app, ClawtClient *client);
/*
 * Which daemon Point and Chat asks: the one the window somebody last
 * used is on.  A bubble already open keeps the one it was opened on.
 */
void clawt_gtk_point_set_client(GtkApplication *app, ClawtClient *client);
/* Whether the key or an open bubble still needs @client's connection. */
gboolean clawt_gtk_point_uses(GtkApplication *app, ClawtClient *client);
void clawt_gtk_point_bind_key(GtkApplication *app);
void clawt_gtk_point_open(GApplication   *app,
                          const gchar    *agent,
                          ClawtPointMode  mode);
void clawt_gtk_point_add_prefs(ClawtWindow        *window,
                               AdwPreferencesPage *page);

/* gtk-zoom.c: app-wide zoom.  The factor is 1.0 until a window binds it. */
void clawt_gtk_bind_zoom(ClawtWindow *self);
gdouble clawt_gtk_zoom_factor(void);
GtkWidget *clawt_gtk_build_zoom_group(ClawtWindow *self);

void
clawt_gtk_set_label_markdown(GtkLabel *label, const gchar *body);

/* ── Defined in gtk-prefs-connectors.c: the connectors page ──────── */

GtkWidget *
clawt_gtk_build_connectors_page(ClawtWindow *self);

void
clawt_gtk_refresh_settings_connectors(ClawtWindow *self);

/* ── Defined in gtk-prefs-devices.c: the paired devices page ─────── */

GtkWidget *
clawt_gtk_build_devices_page(ClawtWindow *self);

void
clawt_gtk_refresh_settings_devices(ClawtWindow *self);

void
clawt_gtk_devices_on_event(ClawtWindow *self, ClawtEvent *event);

/* ── Defined in gtk-prefs-federation.c: linked fleets ─────────────── */

GtkWidget *
clawt_gtk_build_federation_page(ClawtWindow *self);

void
clawt_gtk_refresh_settings_federation(ClawtWindow *self);

void
clawt_gtk_federation_on_event(ClawtWindow *self, ClawtEvent *event);

/* ── Defined in gtk-prefs-folders.c: the shared folders page ─────── */

void
clawt_gtk_append_warning_rows(GtkListBox *list, JsonNode *reply);

GtkWidget *
clawt_gtk_build_shared_folders_page(ClawtWindow *self);

void
clawt_gtk_refresh_settings_folders(ClawtWindow *self);

/* ── Defined in gtk-prefs-integrations.c: the integrations page ──── */

GtkWidget *
clawt_gtk_add_entry(GtkWidget *group, const gchar *title, const gchar *value);

GtkWidget *
clawt_gtk_build_integrations_page(ClawtWindow *self);

JsonObject *
clawt_gtk_find_integration(JsonNode *reply, const gchar *name);

void
clawt_gtk_refresh_settings_integrations(ClawtWindow *self);

/* ── Plain text where markup is the default (VENTURE #476) ──────── */

/*
 * A decision row's question and "going ahead with" line, with Pango
 * markup off (gtk-decisions.c).
 */
void
clawt_gtk_decision_row_set_text(GtkWidget   *row,
                                const gchar *question,
                                const gchar *going);

/* "Show what is masked", for decision @id (gtk-decisions.c). */
GtkWidget *
clawt_gtk_reveal_button(ClawtWindow *self, const gchar *id);

/* A toast whose title is text, never markup (clawt-window.c). */
AdwToast *
clawt_gtk_toast_new(const gchar *text);

/* ── Defined in gtk-matrix-verify.c: Matrix device verification ──── */

/*
 * The Device verification group a Matrix integration's editor shows:
 * start a verification, bootstrap cross-signing, where the recovery key
 * is (VENTURE #476).
 */
GtkWidget *
clawt_gtk_matrix_verify_group(ClawtWindow *self);

/* ── Defined in gtk-prefs-spending.c: the spending page ──────────── */

GtkWidget *
clawt_gtk_build_spending_page(ClawtWindow *self);

void
clawt_gtk_refresh_settings_spending(ClawtWindow *self);

/* ── Defined in gtk-prefs-orchestration.c: the orchestration page ── */

GtkWidget *
clawt_gtk_build_orchestration_page(ClawtWindow *self);

void
clawt_gtk_refresh_settings_orchestration(ClawtWindow *self);

/* ── Defined in gtk-prefs-pack.c: export and import a fleet ──────── */

GtkWidget *
clawt_gtk_build_pack_page(ClawtWindow *self);

/* ── Defined in gtk-prefs-history.c: the history page ────────────── */

GtkWidget *
clawt_gtk_build_history_page(ClawtWindow *self);

void
clawt_gtk_refresh_settings_history(ClawtWindow *self);

/* ── Defined in gtk-prefs-projects.c: the projects page ──────────── */

GtkWidget *
clawt_gtk_build_projects_page(ClawtWindow *self);

void
clawt_gtk_refresh_settings_projects(ClawtWindow *self);

/* ── Defined in gtk-prefs-teams.c: the teams page ────────────────── */

GtkWidget *
clawt_gtk_build_teams_page(ClawtWindow *self);

void
clawt_gtk_refresh_settings_teams(ClawtWindow *self);

/* ── Defined in gtk-routines.c: the routines page ────────────────── */

GtkWidget *
clawt_gtk_build_routine_page(ClawtWindow *self);

void
clawt_gtk_edit_routine(ClawtWindow *self, const gchar *id);

/**
 * clawt_gtk_build_skill_page:
 * @self: the window
 *
 * The fleet's skills, each with its provenance and whatever the scan
 * noticed about it.
 *
 * Returns: (transfer none): the page
 */
GtkWidget *
clawt_gtk_build_skill_page(ClawtWindow *self);

/**
 * clawt_gtk_refresh_skills:
 * @self: the window
 *
 * Rebuilds the skills page from `skill.list`.
 */
void
clawt_gtk_refresh_skills(ClawtWindow *self);

/**
 * clawt_gtk_skill_commands:
 * @self: the window
 *
 * The `/` commands the selected agent's workspace offers, cached.
 *
 * Returns: (transfer none) (nullable): the `skill.commands` reply
 */
JsonNode *
clawt_gtk_skill_commands(ClawtWindow *self);

/**
 * clawt_gtk_skill_commands_forget:
 * @self: the window
 *
 * Drops the cache, so the next `/` asks again.
 */
void
clawt_gtk_skill_commands_forget(ClawtWindow *self);

/**
 * clawt_gtk_skill_expand:
 * @self: the window
 * @line: what was typed, starting with a slash
 * @out: (out) (optional): the prompt to send
 *
 * Asks the daemon what `/name args` means for this agent.
 *
 * Daemon-side on purpose: both graphical clients then send identical
 * text for the same line, and there is one implementation of the
 * argument substitution rather than two that agree until somebody types
 * a `$`.
 *
 * Returns: %TRUE when the line was a command this agent has
 */
gboolean
clawt_gtk_skill_expand(ClawtWindow *self, const gchar *line, gchar **out);

void
clawt_gtk_refresh_routines(ClawtWindow *self);

/* ── Defined in gtk-triggers.c: the triggers page ────────────────── */

GtkWidget *
clawt_gtk_build_trigger_page(ClawtWindow *self);

void
clawt_gtk_refresh_triggers(ClawtWindow *self);

/* ── Defined in gtk-sidebar.c: the sidebar ───────────────────────── */

const gchar *
clawt_gtk_agent_row_data(ClawtWindow *self, const gchar *agent_id, const gchar *key);

void
clawt_gtk_build_agent_menu(ClawtWindow *self);

void
clawt_gtk_note_unread(ClawtWindow *self, ClawtEvent *event, const gchar *from);

void
clawt_gtk_on_row_selected(GtkListBox *box, GtkListBoxRow *row, gpointer user_data);

void
clawt_gtk_refresh_agents(ClawtWindow *self);

/**
 * clawt_gtk_roster_dots_new:
 * @ticker: the window's #ClawtRosterTicker
 * @css_class: the label's class: `clawt-waiting` on an agent row,
 *   `clawt-team-waiting` on a team header
 * @tip: (nullable): the tooltip, clawt_roster_agent_tip()
 *
 * The waiting mark (#198 #306): a label %CLAWT_ROSTER_DOTS_WIDTH
 * characters wide, so the row does not move, that shows the ticker's
 * frame and follows its ::tick for as long as the label lives.  The
 * handler only sets the label's text.
 *
 * Returns: (transfer floating): the label
 */
GtkWidget *
clawt_gtk_roster_dots_new(ClawtRosterTicker *ticker,
                          const gchar       *css_class,
                          const gchar       *tip);

GtkStringList *
clawt_gtk_team_choices(ClawtWindow *self, const gchar *current, GStrv *out_ids);

guint
clawt_gtk_team_index_of(GStrv ids, const gchar *current);

void
clawt_gtk_update_unread_tab(ClawtWindow *self);

void
clawt_gtk_mark_room_read(ClawtWindow *self, const gchar *room_id,
                         const gchar *upto);

/*
 * The notification list (clawt-window.c): asks the daemon for it again,
 * soon, gathering a burst of events into one request.
 */
void
clawt_gtk_refresh_notices(ClawtWindow *self);

/* Whether @agent_id is muted in the last notification list. */
gboolean
clawt_gtk_agent_muted(ClawtWindow *self, const gchar *agent_id);

/* Mutes or unmutes an agent, for every client (notice.mute/unmute). */
void
clawt_gtk_set_agent_muted(ClawtWindow *self, const gchar *agent_id,
                          gboolean muted);

void
clawt_gtk_apply_room_read(ClawtWindow *self, const gchar *room_id,
                          gint64 unread);

/* ── Defined in clawt-window.c: moving between pages ─────────────── */

/**
 * clawt_gtk_show_page:
 * @self: a #ClawtWindow
 * @page: where to go
 *
 * Opens @page, selecting the section it lives under first.
 *
 * Every jump goes through this rather than naming a stack child, because
 * a page is two names now -- its section's and its own -- and the four
 * call sites that used to name one would each have to know which.
 */
void
clawt_gtk_show_page(ClawtWindow *self, ClawtPage page);

/**
 * clawt_gtk_open_settings:
 * @self: a #ClawtWindow
 * @page: (nullable): a Settings page's name (`federation`, `devices`);
 *   %NULL or unknown leaves the dialog on its first page
 *
 * Opens Settings, on @page -- what `clawtilla-gtk --settings PAGE` does.
 */
void
clawt_gtk_open_settings(ClawtWindow *self, const gchar *page);

/**
 * clawt_gtk_current_page:
 * @self: a #ClawtWindow
 *
 * Returns: the page on screen, or %CLAWT_PAGE_CHAT before the window is
 *   built
 */
ClawtPage
clawt_gtk_current_page(ClawtWindow *self);

/**
 * clawt_gtk_set_page_badge:
 * @self: a #ClawtWindow
 * @page: which page the number is about
 * @count: the number, or 0 for none
 * @attention: whether it should be drawn as urgent
 *
 * Puts a number on @page's tab and on its section's, the latter being
 * the sum over the section's pages.
 */
void
clawt_gtk_set_page_badge(ClawtWindow *self, ClawtPage page, guint count,
                         gboolean attention);

/* ── Defined in gtk-tasks.c: the tasks page ──────────────────────── */

GtkWidget *
clawt_gtk_build_task_page(ClawtWindow *self);

void
clawt_gtk_refresh_tasks(ClawtWindow *self);

void
clawt_gtk_show_task(ClawtWindow *self, const gchar *task_id);

/* gtk-board.c: List | Board | Timeline, and the agent page's status card. */
void clawt_gtk_board_install(ClawtWindow *self, GtkWidget *outer,
                             GtkWidget *list_scroll);
void clawt_gtk_board_on_event(ClawtWindow *self, ClawtEvent *event);
void clawt_gtk_board_agent_reset(ClawtWindow *self);
void clawt_gtk_board_mount_agent(ClawtWindow *self);
void clawt_gtk_show_agent_board(ClawtWindow *self, const gchar *agent_id);


/* Build the searchable destination picker and its window action. */
void clawt_gtk_build_navigation(ClawtWindow *self, GtkWidget *parent);

/* ── Defined in gtk-open.c: --open, and a folded request's exchange ─ */

/*
 * Opens a `--open` target held while the daemon was not yet answering.
 * Called once the first connection has filled the window in.
 */
void
clawt_gtk_open_pending(
	ClawtWindow *self
);

/*
 * The side panel listing a peer's requests to @agent_id and its written
 * answers, from the room's history filtered by clawt_chat_exchange().
 */
void
clawt_gtk_show_exchange(
	ClawtWindow *self,
	const gchar *agent_id,
	const gchar *peer_id
);

/* ── Defined in gtk-call.c: talking to an agent ──────────────────── */

/* The card of the call that is on, hidden until there is one. */
GtkWidget *clawt_gtk_call_build(ClawtWindow *self);

/* The lines for calls held in other clients, after the card. */
GtkWidget *clawt_gtk_call_build_others(ClawtWindow *self);

/* Asks which calls there are; drawn when the daemon has said. */
void clawt_gtk_call_refresh(ClawtWindow *self);

/* The telephone for the header, after the card. */
GtkWidget *clawt_gtk_call_build_button(ClawtWindow *self);

/* Says whom the telephone calls, for the selected conversation. */
void clawt_gtk_call_sync(ClawtWindow *self);

/* Hangs up, while the daemon the call is on can still be told. */
void clawt_gtk_call_leave(ClawtWindow *self);

/* And lets go of all of it: the window closes. */
void clawt_gtk_call_free(ClawtWindow *self);

/* `call.*` */
void clawt_gtk_call_on_event(ClawtWindow *self, ClawtEvent *event);

/* The rules for the card, appended to the structure sheet. */
const gchar *clawt_gtk_call_css(void);

/* ── Defined in gtk-view.c: remote view ──────────────────────────── */

/* Makes the window's host for its current client; again after a switch. */
void clawt_gtk_view_attach(ClawtWindow *self);

/* Drops the host and its timer; the daemon ends this client's leases. */
void clawt_gtk_view_detach(ClawtWindow *self);

/* The eye and its options menu, for the composer row. */
GtkWidget *clawt_gtk_view_build_controls(ClawtWindow *self);

/* The coloured banner above the composer. */
GtkWidget *clawt_gtk_view_build_banner(ClawtWindow *self);

/* Redraws the eye, banner and tone for the selected conversation. */
void clawt_gtk_view_sync(ClawtWindow *self);

/*
 * @body with the remote-view context line in front, when this window
 * turned remote view on for the selected conversation; otherwise a copy.
 */
gchar *clawt_gtk_view_decorate(ClawtWindow *self, const gchar *body);

/* The rules for the remote-view tones, appended to the structure sheet. */
gchar *clawt_gtk_view_css(void);

G_END_DECLS
