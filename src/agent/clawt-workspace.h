/*
 * clawt-workspace.h - The standard file set in an agent's workspace
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib.h>

#include "config/clawt-config.h"

G_BEGIN_DECLS

/* See clawt-file-plan.h; named here by its struct to avoid a second typedef. */
struct _ClawtFilePlan;

/**
 * ClawtWorkspaceFile:
 * @name: the file's name in the workspace
 * @title: one line for a listing
 * @identity: %TRUE when it belongs in the system prompt
 * @generated: %TRUE when clawtilla writes it rather than scaffolding it
 *
 * One entry in the standard workspace file set.
 *
 * @generated separates the files clawtilla keeps current from the ones
 * it lays down once and then leaves alone. Only .mcp.json is generated,
 * and even that one is merged rather than replaced -- the "clawtilla"
 * server in it is clawtilla's, everything beside it is yours.
 */
typedef struct {
    const gchar *name;
    const gchar *title;
    gboolean     identity;
    gboolean     generated;
} ClawtWorkspaceFile;

/**
 * clawt_workspace_files:
 * @n_files: (out) (optional): how many
 *
 * The standard file set, in the order an agent should read it.
 *
 * The org files are the content and the source of truth, and libreclaw
 * concatenates them into the system prompt. AGENTS.md lists them in this
 * order without including any (an `@` include would load each a second
 * time), and CLAUDE.md is one line pointing at AGENTS.md -- so a tool that
 * looks for either finds the same list, and there is one list to keep
 * current rather than two that drift.
 *
 * Note that AGENTS.org and AGENTS.md are different things: the org file
 * is how the agent works, the markdown file is the list.
 *
 * Returns: (transfer none) (array length=n_files): the file set
 */
const ClawtWorkspaceFile *
clawt_workspace_files(guint *n_files);

/**
 * clawt_workspace_identity_files:
 *
 * The subset that goes into the system prompt, in order.
 *
 * This is what `persona.identity_files` defaults to. README.org is left
 * out on purpose: it describes the workspace to a person reading the
 * directory, and paying for it in every turn's context buys nothing.
 *
 * Returns: (transfer full) (array zero-terminated=1): the file names
 */
GStrv
clawt_workspace_identity_files(void);

/**
 * clawt_workspace_detect_identity_files:
 * @workspace: a directory that may already hold a persona
 *
 * The identity files an imported workspace already has, in load order.
 *
 * clawtilla spells its identity files in org; a workspace that grew up
 * elsewhere keeps the same concerns in markdown, and the two sets never
 * collide -- so an import copied a complete persona in and scaffolded a
 * blank .org beside every file of it, and the agent loaded the blanks.
 *
 * Returns %NULL when the workspace holds any of clawtilla's own .org
 * identity files: one that already speaks this spelling has chosen.
 *
 * Returns: (transfer full) (nullable) (array zero-terminated=1): the
 *   files to adopt, or %NULL if there is nothing to adopt
 */
GStrv
clawt_workspace_detect_identity_files(const gchar *workspace);

/**
 * clawt_workspace_effective_identity_files:
 * @agent: the agent's configuration
 *
 * The identity files this agent will actually load.
 *
 * A configured list wins; an inline `persona.system_prompt` makes the
 * question moot and the answer is empty; otherwise it is the standard
 * set. The scaffolder and the renderer both ask, because a file one
 * writes and the other never reads is not a starting point -- it is
 * clutter contradicting the files that *are* read.
 *
 * Returns: (transfer full) (array zero-terminated=1): the files, possibly
 *   empty, never %NULL
 */
GStrv
clawt_workspace_effective_identity_files(ClawtAgentConfig *agent);

/**
 * clawt_workspace_scaffold:
 * @agent: the agent's configuration
 * @error: (out) (optional): return location for a #GError
 *
 * Writes any missing file in the standard set into the agent's workspace.
 *
 * Existing files are never touched. The defaults are a starting point the
 * user is expected to edit, and rewriting them on every start would throw
 * away exactly the work this exists to make possible.
 *
 * Returns: %TRUE on success
 */
gboolean
clawt_workspace_scaffold(ClawtAgentConfig  *agent,
                         GError           **error);

/**
 * clawt_workspace_scaffold_with_mission:
 * @agent: the agent's configuration
 * @mission: (nullable): what this agent is for, in prose
 * @mission_written: (out) (optional): %TRUE when @mission reached SOUL.org
 * @error: (out) (optional): return location for a #GError
 *
 * Scaffolds the workspace, with @mission as the agent's mission.
 *
 * @mission is the persona an operator writes when creating an agent. It
 * belongs in SOUL.org and nowhere else: an inline `persona.system_prompt`
 * *replaces* the identity files rather than adding to them, so putting it
 * there would trade a discarded persona for a discarded IDENTITY.org and
 * TOOLS.org -- and an agent that has to discover what computer it has
 * spends its first turns finding out.
 *
 * An existing SOUL.org still wins, because it is somebody's work. That is
 * what @mission_written is for: the caller can say the purpose did not
 * land instead of leaving whoever wrote it believing it did.
 *
 * With @mission %NULL this is exactly clawt_workspace_scaffold().
 *
 * Returns: %TRUE on success
 */
gboolean
clawt_workspace_scaffold_with_mission(ClawtAgentConfig  *agent,
                                      const gchar       *mission,
                                      gboolean          *mission_written,
                                      GError           **error);

/**
 * clawt_workspace_write_mcp_config:
 * @config: (nullable): the fleet configuration, for shared integrations
 * @agent: the agent's configuration
 * @daemon_socket: (nullable): the daemon's IPC socket
 * @state_dir: the agent's state directory, which holds its token
 * @error: (out) (optional): return location for a #GError
 *
 * Writes `.mcp.json` into the agent's workspace.
 *
 * This is what puts clawtilla's orchestration tools into the agent's
 * session. An agent runs an AI CLI, and the only way such a CLI can be
 * given tools is a config naming an MCP server to talk to; the CLI finds
 * this file in its working directory by itself, the same way it finds
 * CLAUDE.md.
 *
 * It is also how a `mcp` integration reaches an agent: one entry per
 * integration in scope, so a tool server configured once for the fleet
 * arrives in every agent's file without any of them being edited by
 * hand.
 *
 * Rewritten on every start, unlike the org files: it is generated rather
 * than authored, and a stale copy points the agent at a socket that has
 * moved.  Only the keys clawtilla owns are rewritten -- `clawtilla` and
 * anything beginning `clawtilla-`.  Everything else in the file is
 * carried across untouched, because this is the file people add their own
 * MCP servers to.
 *
 * With @config %NULL the built-in servers are still written and no shared
 * integration is: an agent's own tools do not depend on there being a
 * fleet around it.
 *
 * Returns: %TRUE on success
 */
gboolean
clawt_workspace_write_mcp_config(ClawtConfig      *config,
                                 ClawtAgentConfig *agent,
                                 const gchar      *daemon_socket,
                                 const gchar      *state_dir,
                                 GError          **error);

/**
 * clawt_workspace_claude_settings_path:
 * @state_dir: the agent's state directory
 *
 * Where the Claude settings an agent's CLI is started with live: the
 * PreToolUse policy hook for an agent with action rules, and the
 * environment that turns Claude Code's background tasks off for every
 * agent that runs it.  Written by clawt_workspace_write_mcp_config() for
 * an agent clawt_workspace_agent_needs_claude_settings() is true of, and
 * named in its generated config as `ai.claude.settings_path`.
 *
 * Returns: (transfer full): the path
 */
gchar *clawt_workspace_claude_settings_path(const gchar *state_dir);

/**
 * clawt_workspace_agent_needs_claude_settings:
 * @agent: an agent
 *
 * Whether @agent is given Claude settings: it has action rules (the
 * policy hook), or its CLI is Claude Code (the environment that turns
 * the CLI's background tasks off).
 *
 * Returns: %TRUE if the settings are written and named
 */
gboolean clawt_workspace_agent_needs_claude_settings(ClawtAgentConfig *agent);

/**
 * clawt_workspace_update_tools_org:
 * @config: (nullable): the fleet configuration, for shared integrations
 * @agent: the agent's configuration
 * @error: (out) (optional): return location for a #GError
 *
 * Rewrites the integrations section of the agent's `TOOLS.org`.
 *
 * TOOLS.org is scaffolded once and then belongs to whoever edits it, so
 * clawtilla owns a marked region of it and nothing else: the region is
 * replaced, everything around it is kept, and a file that has lost its
 * markers gets them appended rather than being rewritten.
 *
 * It exists because an integration nobody told the agent about is an
 * integration it does not use.  A Matrix channel is invisible from
 * inside a session -- messages simply arrive -- and an MCP server's tools
 * appear with no indication of who they reach or whether a person is on
 * the other end.
 *
 * Skips the write when nothing changed, so an editor with the file open
 * does not reload it on every daemon start.
 *
 * Returns: %TRUE on success
 */
gboolean
clawt_workspace_update_tools_org(ClawtConfig      *config,
                                 ClawtAgentConfig *agent,
                                 GError          **error);

/**
 * clawt_workspace_update_tool_list:
 * @agent: the agent's configuration
 * @listing: org text naming the tools it actually has
 * @error: (out) (optional): return location for a #GError
 *
 * Writes the tools clawtilla is offering this agent *right now* into a
 * marked region of `TOOLS.org` of its own.
 *
 * The file used to carry a table written when the workspace was
 * scaffolded and never touched again, so a tool granted afterwards never
 * appeared -- and an agent reading its own file concluded it did not
 * have one, which was true of the file and false of the fleet.
 *
 * Returns: %TRUE on success
 */
gboolean
clawt_workspace_update_tool_list(ClawtAgentConfig *agent,
                                 const gchar      *listing,
                                 GError          **error);

/**
 * clawt_workspace_update_computer:
 * @agent: the agent's configuration
 * @described: what its computer is, from
 *   clawt_agent_describe_computer()
 * @error: (out) (optional): return location for a #GError
 *
 * Writes the agent's *live* computer into a marked region of
 * `TOOLS.org`.
 *
 * The scaffolded "Your computer" section is written once and then
 * belongs to whoever edits the file, so it describes the machine as it
 * was the day the workspace was made. Shared folders are exactly what
 * changes afterwards: a fleet default added in Settings reaches every
 * agent's computer and reached no agent's file, so an agent had a
 * directory it was never told about and could only find by calling a
 * tool it had no reason to call.
 *
 * Same shape as the tool list beside it, and the same reason: an agent
 * believes its own file, because the file is in the prompt and a tool
 * call is something it has to decide to make.
 *
 * Returns: %TRUE on success
 */
gboolean
clawt_workspace_update_computer(ClawtAgentConfig *agent,
                                const gchar      *described,
                                GError          **error);

/**
 * clawt_workspace_find_profile_picture:
 * @workspace: the agent's own directory
 *
 * The auto-detected profile picture, if this workspace has one.
 *
 * The **only** place that knows where a picture lives: a file named
 * `profile-picture.png`, `.jpg`, `.jpeg` or `.webp` directly in
 * @workspace, tried in that fixed order regardless of what the
 * filesystem would otherwise hand back for a directory listing -- so two
 * of them present resolve the same way on every call rather than by
 * whichever order `readdir()` happens to return.
 *
 * A directory of that name is not a picture, and a file this process
 * cannot read is reported the same as no file at all: this is a
 * fallback with no caller to hand an error to, and a fallback that can
 * fail is not one.
 *
 * Nothing else in the tree guesses. `clawt_avatar_resolve_path()` is
 * what layers `agents.avatar` in front of this.
 *
 * Returns: (transfer full) (nullable): the picture's path, or %NULL if
 *   @workspace has none
 */
gchar *
clawt_workspace_find_profile_picture(const gchar *workspace);

/**
 * clawt_workspace_update_skills:
 * @agent: the agent's configuration
 * @described: org text naming the skills it has, from
 *   clawt_skill_provision_describe()
 * @error: (out) (optional): return location for a #GError
 *
 * Writes the agent's assigned skills into a marked region of `TOOLS.org`
 * of its own -- the fourth region clawtilla owns in that file.
 *
 * A skill arrives as a symlink in a directory the agent's CLI happens to
 * scan, which is the least discoverable route anything in this system
 * takes.  Nothing in a session says the fleet chose these deliberately,
 * or that the one-line description is a summary rather than the
 * procedure.  Same reasoning as the tool list beside it: an agent
 * believes its own file, because the file is in the prompt and looking
 * something up is a decision it has to make.
 *
 * Returns: %TRUE on success
 */
gboolean
clawt_workspace_update_skills(ClawtAgentConfig *agent,
                              const gchar      *described,
                              GError          **error);

/**
 * clawt_workspace_update_operator_profile:
 * @agent: the agent's configuration
 * @profile: (nullable): the profile as org text, from
 *   clawt_operator_profile_render(), or %NULL to remove it
 * @error: (out) (optional): return location for a #GError
 *
 * Writes what the fleet knows about its operator into a marked region of
 * `USER.org`.
 *
 * This is what makes a new agent start knowing how the person works
 * rather than learning it again: USER.org is already one of the identity
 * files loaded into every system prompt, so the profile arrives in the
 * agent's context without any new mechanism.
 *
 * A marked region and not the file, because USER.org is scaffolded with
 * headings for somebody to fill in and then belongs to them. And every
 * agent rather than only a newly created one -- a fleet that learnt
 * something in March and told only the agents made after it has two
 * halves that know different things and no way to tell which is which.
 *
 * %NULL, or an empty profile, removes the region. `memories.operator_profile`
 * being turned off must leave nothing behind in a prompt.
 *
 * Returns: %TRUE on success
 */
gboolean
clawt_workspace_update_operator_profile(ClawtAgentConfig *agent,
                                        const gchar      *profile,
                                        GError          **error);

/**
 * clawt_workspace_file_path:
 * @agent: the agent's configuration
 * @name: a file name from the standard set, or any other name
 *
 * Resolves a workspace-relative name to a full path.
 *
 * Refuses a name containing a path separator or "..", because this is
 * reached from an IPC request and a client that could name
 * "../../secrets" would be reading another agent's credentials.
 *
 * Returns: (transfer full) (nullable): the path, or %NULL if @name is not
 *   a plain file name
 */
gchar *
clawt_workspace_file_path(ClawtAgentConfig *agent,
                          const gchar      *name);

/**
 * ClawtImportMode:
 * @CLAWT_IMPORT_COPY: recursively copy the source into the workspace
 * @CLAWT_IMPORT_LINK: symlink the workspace at the source
 * @CLAWT_IMPORT_GIT: clone a git repository, as a submodule where that
 *   is possible
 *
 * How an existing agent's files become a clawtilla workspace.
 *
 * A copy is the safe default and is a *fork*: the original stops being
 * the thing the agent reads the moment it is made, so editing either
 * afterwards is editing one of two diverging directories. That is right
 * for adopting somebody else's agent and wrong for the case people
 * actually hit -- a workspace they are already maintaining somewhere
 * they like it, which they want clawtilla to *use* rather than to take
 * a snapshot of.
 */
typedef enum {
    CLAWT_IMPORT_COPY = 0,
    CLAWT_IMPORT_LINK,
    CLAWT_IMPORT_GIT
} ClawtImportMode;

/**
 * clawt_import_mode_count:
 *
 * How many import modes a client should offer.
 *
 * Walked rather than named, for the reason the computer types and the
 * colour schemes both record: two hand-written copies is how a mode
 * came to be offered by one client and not the other.
 *
 * Returns: the number of modes
 */
guint clawt_import_mode_count(void);

/**
 * clawt_import_mode_nth:
 * @n: an index below clawt_import_mode_count()
 *
 * Returns: the mode at @n, safest first
 */
ClawtImportMode clawt_import_mode_nth(guint n);

/**
 * clawt_import_mode_nth_nick:
 * @n: an index below clawt_import_mode_count()
 *
 * Returns: (transfer none): the spelling sent on the wire
 */
const gchar *clawt_import_mode_nth_nick(guint n);

/**
 * clawt_import_mode_nth_label:
 * @n: an index below clawt_import_mode_count()
 *
 * Says what the mode *does to the original*, which is the question
 * somebody is answering when they choose one.
 *
 * Returns: (transfer none): the label, never %NULL
 */
const gchar *clawt_import_mode_nth_label(guint n);

/**
 * clawt_import_mode_from_nick:
 * @nick: (nullable): a spelling from a form, a flag or an IPC payload
 *
 * Returns: the mode, or %CLAWT_IMPORT_COPY for anything unrecognised --
 *   the safest of the three, and the one that cannot touch a directory
 *   somebody else is using
 */
ClawtImportMode clawt_import_mode_from_nick(const gchar *nick);

/**
 * clawt_import_mode_takes_url:
 * @mode: a #ClawtImportMode
 *
 * Whether @mode's source is a git URL rather than a directory.
 *
 * Asked rather than compared against "git" in each client, so a client
 * cannot end up offering a folder chooser for a mode that needs a URL.
 *
 * Returns: %TRUE for %CLAWT_IMPORT_GIT
 */
gboolean clawt_import_mode_takes_url(ClawtImportMode mode);

/**
 * clawt_workspace_adopt:
 * @mode: how to adopt @source
 * @source: a directory, or a git URL for %CLAWT_IMPORT_GIT
 * @workspace: where the agent's workspace goes
 * @keep_git: whether a copy brings the source's .git directory with it
 * @out_files: (out) (optional): how many files a copy wrote
 * @out_detail: (out) (optional) (transfer full): one sentence saying
 *   what actually happened, for a client to show
 * @error: (out) (optional): return location for a #GError
 *
 * The one implementation of every import mode, so the CLI, the GTK
 * client and the web client cannot disagree about what `--link` means.
 *
 * @out_detail exists because two of the three modes have an outcome the
 * caller could not predict: a git import becomes a submodule only when
 * the workspace root is inside a repository, and saying which happened
 * is the difference between a workspace somebody's `git status` will
 * track and one it will not.
 *
 * Every mode refuses a @workspace that already exists.  A copy is made
 * in `<workspace>.importing-XXXXXX` and renamed into place when it is
 * whole; a failed copy removes it, and one a dead daemon left is cleared
 * by the next import of the same workspace.  This blocks for as long as
 * the copy or the clone takes, so the daemon calls it on a pool thread.
 *
 * Returns: %TRUE if the workspace now exists
 */
gboolean
clawt_workspace_adopt(ClawtImportMode   mode,
                      const gchar      *source,
                      const gchar      *workspace,
                      gboolean          keep_git,
                      guint            *out_files,
                      gchar           **out_detail,
                      GError          **error);

/**
 * clawt_workspace_git_toplevel:
 * @path: a directory, which need not exist
 *
 * The git repository @path would live inside, if any.
 *
 * Separate and pure-ish so the submodule decision can be asserted on
 * without standing up a repository around the developer's own home
 * directory -- and because "is this a repo" is asked twice, once to
 * decide and once to report which happened.
 *
 * Returns: (transfer full) (nullable): the repository's top level, or
 *   %NULL when @path is not inside one
 */
gchar *
clawt_workspace_git_toplevel(const gchar *path);

/**
 * CLAWT_ARG_LIMIT:
 *
 * How long a single `execve` argument may be, in bytes.
 *
 * `MAX_ARG_STRLEN`: 32 pages, and *not* `ARG_MAX`, which is the total and
 * is 2MB on this machine.  Headroom in the total buys nothing -- the
 * kernel refuses the whole call over one long word -- which is what makes
 * the failure read as impossible until you know the per-argument limit
 * exists.
 *
 * The limit counts the terminating NUL, so the longest argument that
 * works is one byte short of this.  Measured rather than reasoned about:
 * 131071 bytes in one argument runs, 131072 is `E2BIG`.
 */
#define CLAWT_ARG_LIMIT (131072)

/**
 * ClawtIdentityFile:
 * @name: the file, as `persona.identity_files` names it
 * @bytes: what it contributes to the assembled prompt, header included
 * @present: %FALSE when the workspace has no such file
 *
 * One line of the breakdown.
 */
typedef struct {
    gchar    *name;
    gsize     bytes;
    gboolean  present;
} ClawtIdentityFile;

/**
 * ClawtIdentitySize:
 * @total: the assembled system prompt, in bytes
 * @limit: %CLAWT_ARG_LIMIT, carried so a reader needs nothing else
 * @present: how many of the named files the workspace actually has
 * @files: (element-type ClawtIdentityFile): the breakdown, biggest first
 *
 * What an agent's persona costs, and where the cost is.
 */
typedef struct {
    gsize      total;
    gsize      limit;
    guint      present;
    GPtrArray *files;
} ClawtIdentitySize;

/**
 * clawt_identity_size_free: (skip)
 * @self: (nullable) (transfer full): a measurement
 *
 * Releases it.
 */
void clawt_identity_size_free(ClawtIdentitySize *self);

/**
 * clawt_workspace_measure_identity: (skip)
 * @agent: the agent's configuration
 *
 * How large this agent's system prompt will be, and which files make it
 * so.
 *
 * An agent whose identity files exceed %CLAWT_ARG_LIMIT could not be
 * spawned at all on a backend that passes the prompt as an argument, and
 * the failure was an opaque `Argument list too long` naming neither the
 * files, the size, nor the limit.  It is also silent right up to the
 * cliff: an agent at 130000 bytes behaves perfectly and the next
 * paragraph anybody adds kills it -- and the scaffolding actively
 * encourages the growth, since the generated `AGENTS.org` tells the agent
 * to keep `PROJECTS.org` current and `PROJECTS.org` is an identity file.
 *
 * The arithmetic is libreclaw's, not an approximation of it:
 * `lc_agent_context_load_identity()` appends `"# <name>\n\n<contents>\n\n"`
 * per readable file, so that is what is counted, and a file it cannot
 * read contributes nothing rather than being skipped from the list.  The
 * contents are measured with `strlen()` for the same reason -- the
 * assembly is a `printf`, which stops at the first NUL, so a file with an
 * embedded NUL costs less than its size on disk.
 *
 * A resumed session is never handed a system prompt, so an agent that has
 * outgrown the limit goes on working until something starts a *fresh*
 * session.  That is why the symptom appears long after the file that
 * caused it was written, and why the measurement is worth showing before
 * anything fails.
 *
 * Returns: (transfer full): the measurement; never %NULL
 */
ClawtIdentitySize *clawt_workspace_measure_identity(ClawtAgentConfig *agent);

/**
 * clawt_workspace_identity_verdict:
 * @size: a measurement
 *
 * What to say about it, or %NULL when there is nothing to say.
 *
 * One sentence naming the byte count, the limit, and the files that
 * account for it, largest first -- the three things the kernel's own
 * error names none of.  Written here rather than in each caller because
 * the daemon warns with it, the CLI prints it and both graphical clients
 * draw it, and four spellings of the same finding is four chances to
 * describe it differently.
 *
 * %NULL below clawt_identity_notice_bytes(): a byte count on every agent
 * is noise, and noise is what stops the one that matters from being
 * read.
 *
 * Returns: (transfer full) (nullable): the sentence, or %NULL
 */
gchar *clawt_workspace_identity_verdict(ClawtIdentitySize *size);

/**
 * CLAWT_IDENTITY_NOTICE_PERCENT:
 *
 * How full is worth mentioning.
 *
 * 80%, so there is room to act while the agent still starts.  Below it
 * nothing is said at all, because a measurement reported on every agent
 * is one nobody reads on the agent it matters for.
 *
 * A percentage rather than a ratio, and applied with integer arithmetic,
 * because this is a boundary and a boundary has to have exactly one
 * value.  `(gsize)(limit * 0.8)` and `total < limit * 0.8` disagree by
 * one byte -- the first truncates and the second does not -- so a test
 * written against either spelling fails against the other for a reason
 * that has nothing to do with the feature.
 */
#define CLAWT_IDENTITY_NOTICE_PERCENT (80)

/**
 * clawt_identity_notice_bytes:
 * @limit: %CLAWT_ARG_LIMIT, or a measurement's own copy of it
 *
 * The one value the threshold has.
 *
 * Returns: the smallest total worth saying anything about
 */
gsize clawt_identity_notice_bytes(gsize limit);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtIdentitySize, clawt_identity_size_free)

/**
 * CLAWT_WORKSPACE_VIEW_SERVER:
 *
 * The `.mcp.json` key of remote view's relay.  Prefixed like every key
 * clawtilla owns, so the merge drops it when tools.remote_view goes off.
 */
#define CLAWT_WORKSPACE_VIEW_SERVER "clawtilla-view"

/**
 * clawt_workspace_view_relay_argv:
 * @config: (nullable): the fleet configuration, for `--config`
 * @agent_id: the agent the relay serves
 * @daemon_socket: (nullable): the agent's own socket
 *
 * Remote view's relay command line, as an agent's `.mcp.json` names it:
 * `clawtilla [--config C] [--socket S] view relay --agent ID`.  It
 * carries no token: the agent's own socket is the identity.
 *
 * Returns: (transfer full) (array zero-terminated=1): the argv
 *
 * Since: 0.93.0
 */
GStrv clawt_workspace_view_relay_argv(ClawtConfig *config,
                                      const gchar *agent_id,
                                      const gchar *daemon_socket);

/**
 * clawt_workspace_connector_relay_argv:
 * @config: the fleet configuration
 * @connector: the connector's integration name
 * @agent_id: (nullable): the agent whose action rules each call is asked
 *   of
 * @daemon_socket: (nullable): the daemon's socket, for those questions
 * @app_call: %TRUE for the relay that carries an MCP app's own calls
 *   (`--app-call`), %FALSE for the agent's
 *
 * The connector relay's command line -- the one spelling, used for an
 * agent's `.mcp.json` entry and for the relay the daemon starts when an
 * app in chat calls its own server's tools.
 *
 * Returns: (transfer full) (array zero-terminated=1): the argv
 */
GStrv clawt_workspace_connector_relay_argv(ClawtConfig *config,
                                           const gchar *connector,
                                           const gchar *agent_id,
                                           const gchar *daemon_socket,
                                           gboolean     app_call);

/**
 * clawt_workspace_venture_user:
 * @config: the fleet configuration
 * @agent_id: an agent
 *
 * The VENTURE username the agent's own token belongs to, as the task
 * mirror last learned it from whoami (since 0.50.0), kept in the
 * agent's state directory so a restart renders the same TOOLS.org.
 *
 * Returns: (transfer full) (nullable): the username, or %NULL before
 *   the mirror has asked
 */
gchar *clawt_workspace_venture_user(ClawtConfig *config,
                                    const gchar *agent_id);

/**
 * clawt_workspace_set_venture_user:
 * @config: the fleet configuration
 * @agent_id: an agent
 * @username: what whoami said its token belongs to
 * @error: (out) (optional): return location for a #GError
 *
 * Keeps @username for clawt_workspace_venture_user(), written only when
 * it differs from what is kept.
 *
 * Returns: %TRUE when it changed, so TOOLS.org is worth rewriting;
 *   %FALSE when it did not, or on error (with @error set)
 */
gboolean clawt_workspace_set_venture_user(ClawtConfig  *config,
                                          const gchar  *agent_id,
                                          const gchar  *username,
                                          GError      **error);

/**
 * clawt_workspace_update_projects:
 * @agent: an agent's configuration
 * @described: (nullable): the projects it works in, as org text; %NULL or
 *   empty removes the region
 * @error: (out) (optional): return location for a #GError
 *
 * Writes the `# BEGIN clawtilla projects` region of PROJECTS.org, above
 * the agent's own text and capped at 4 KiB; the file is written only when
 * the text changed (since 0.40.0).
 *
 * Returns: %TRUE unless the file could not be written
 */
gboolean clawt_workspace_update_projects(ClawtAgentConfig *agent,
                                         const gchar      *described,
                                         GError          **error);

/* ── Plans (VENTURE #358) ────────────────────────────────────────── */

/*
 * Each clawt_workspace_plan_*() works out what its clawt_workspace_*()
 * namesake writes -- the same content, from the same config -- and adds
 * it to @plan instead of doing it.  They read the config and nothing on
 * disk, so they belong on the thread that owns the config; the plan is
 * applied wherever the I/O is allowed (the daemon's render worker).  The
 * old names remain, as a plan applied on the calling thread, for the CLI
 * and the tests.
 */

/**
 * clawt_workspace_plan_scaffold: (skip)
 * @agent: the agent
 * @mission: (nullable): a purpose for SOUL.org
 * @plan: where the writes go
 * @error: (out) (optional): when the agent has no workspace
 *
 * Returns: %FALSE when there is no workspace to scaffold
 */
gboolean clawt_workspace_plan_scaffold(ClawtAgentConfig      *agent,
                                       const gchar           *mission,
                                       struct _ClawtFilePlan *plan,
                                       GError               **error);

/**
 * clawt_workspace_plan_mcp_config: (skip)
 * @config: (nullable): the fleet's config
 * @agent: the agent
 * @daemon_socket: (nullable): the socket its clients dial
 * @state_dir: its state directory
 * @plan: where the writes go
 * @error: (out) (optional): an integration that cannot be described
 *
 * The .mcp.json merge and the CLI settings file beside it.
 *
 * Returns: %FALSE when an integration's entry cannot be built
 */
gboolean clawt_workspace_plan_mcp_config(ClawtConfig           *config,
                                         ClawtAgentConfig      *agent,
                                         const gchar           *daemon_socket,
                                         const gchar           *state_dir,
                                         struct _ClawtFilePlan *plan,
                                         GError               **error);

/**
 * clawt_workspace_plan_tools_org: (skip)
 * @config: (nullable): the fleet's config
 * @agent: the agent
 * @plan: where the write goes
 *
 * The integrations region of TOOLS.org.
 */
void clawt_workspace_plan_tools_org(ClawtConfig           *config,
                                    ClawtAgentConfig      *agent,
                                    struct _ClawtFilePlan *plan);
/**
 * clawt_workspace_plan_tool_list: (skip)
 * @agent: the agent
 * @listing: its tools
 * @plan: where the write goes
 *
 * The tool list region of TOOLS.org.
 */
void clawt_workspace_plan_tool_list(ClawtAgentConfig      *agent,
                                    const gchar           *listing,
                                    struct _ClawtFilePlan *plan);
/**
 * clawt_workspace_confined_tools_text:
 * @agent: the agent
 *
 * What an agent with `computer.confine_tools` on is told about where it
 * works: its own shell and file tools are gone, which clawtilla tools do
 * the work, and where its workspace, a task's checkout and its
 * conversation's directory are inside the computer.  One text for the
 * prompt suffix and the computer region of TOOLS.org, so the two cannot
 * disagree.
 *
 * Returns: (transfer full) (nullable): the text, or %NULL for an agent
 *   that is not confined
 *
 * Since: 0.89.0
 */
gchar *clawt_workspace_confined_tools_text(ClawtAgentConfig *agent);

/**
 * clawt_workspace_plan_computer: (skip)
 * @agent: the agent
 * @described: (nullable): its computer; nothing is planned without one
 * @plan: where the write goes
 *
 * The computer region of TOOLS.org.
 */
void clawt_workspace_plan_computer(ClawtAgentConfig      *agent,
                                   const gchar           *described,
                                   struct _ClawtFilePlan *plan);
/**
 * clawt_workspace_plan_skills: (skip)
 * @agent: the agent
 * @described: (nullable): its skills; nothing is planned without them
 * @plan: where the write goes
 *
 * The skills region of TOOLS.org.
 */
void clawt_workspace_plan_skills(ClawtAgentConfig      *agent,
                                 const gchar           *described,
                                 struct _ClawtFilePlan *plan);
/**
 * clawt_workspace_plan_operator_profile: (skip)
 * @agent: the agent
 * @profile: (nullable): the profile; %NULL removes the region
 * @plan: where the write goes
 *
 * The operator profile region of USER.org.
 */
void clawt_workspace_plan_operator_profile(ClawtAgentConfig      *agent,
                                           const gchar           *profile,
                                           struct _ClawtFilePlan *plan);
/**
 * clawt_workspace_plan_operator_profile_deferred: (skip)
 * @agent: the agent
 * @render: works the profile out, on the render worker; %NULL or an
 *   empty profile removes the region
 * @data: (transfer full): for @render
 * @destroy: (nullable): frees @data
 * @plan: where the write goes
 *
 * clawt_workspace_plan_operator_profile() with the profile read where
 * the plan is applied rather than where it is made: reading OPERATOR.org
 * and the fleet's memory store is I/O, and the plan is made on the
 * daemon's main context.
 */
void clawt_workspace_plan_operator_profile_deferred(
    ClawtAgentConfig      *agent,
    gchar               *(*render)(gpointer data),
    gpointer               data,
    GDestroyNotify         destroy,
    struct _ClawtFilePlan *plan);
/**
 * clawt_workspace_plan_projects: (skip)
 * @agent: the agent
 * @described: (nullable): its projects; %NULL removes the region
 * @plan: where the write goes
 *
 * The projects region of PROJECTS.org.
 */
void clawt_workspace_plan_projects(ClawtAgentConfig      *agent,
                                   const gchar           *described,
                                   struct _ClawtFilePlan *plan);

/**
 * clawt_workspace_plan_roots: (skip)
 * @agent: the agent
 * @plan: a plan for its files
 *
 * Tells @plan which directories @agent can write and whether the links
 * in them are followed (clawt_file_plan_add_root()).  Every
 * `clawt_workspace_plan_` call does it for itself; a caller that adds an
 * op for a file of the agent's by path has to.
 */
void clawt_workspace_plan_roots(ClawtAgentConfig      *agent,
                                struct _ClawtFilePlan *plan);

/**
 * clawt_workspace_plan_venture_user: (skip)
 * @config: the fleet's config
 * @agent_id: the agent
 * @username: its VENTURE user
 * @plan: where the write goes
 *
 * Keeps the name clawt_workspace_venture_user() reads, unless it is
 * already kept.
 */
void clawt_workspace_plan_venture_user(ClawtConfig           *config,
                                       const gchar           *agent_id,
                                       const gchar           *username,
                                       struct _ClawtFilePlan *plan);

/**
 * clawt_workspace_measure_identity_files: (skip)
 * @workspace: (nullable): the workspace
 * @follow: clawt_agent_config_follows_links() for the agent
 * @names: the identity files, in load order
 *
 * clawt_workspace_measure_identity() from what it reads off the agent's
 * config, so it can run where the config cannot be read.
 *
 * Returns: (transfer full): the measurement; never %NULL
 */
ClawtIdentitySize *
clawt_workspace_measure_identity_files(const gchar         *workspace,
                                       gboolean             follow,
                                       const gchar * const *names);

G_END_DECLS
