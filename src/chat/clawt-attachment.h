/*
 * clawt-attachment.h - Files an agent sends to its operator
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#ifndef CLAWT_ATTACHMENT_H
#define CLAWT_ATTACHMENT_H

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <gio/gio.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/**
 * CLAWT_ATTACHMENT_MARKER:
 *
 * The line that introduces an attachment block in a message body.
 *
 * A transcript is rebuilt from what the daemon stored, so the only way
 * back to "this message had a picture on it" is to recognise the line
 * that was written.  Both clients match on this prefix, and it lives
 * here rather than in either of them because a client that spelled it
 * differently would draw no previews and say nothing about why.
 */
#define CLAWT_ATTACHMENT_MARKER "[clawtilla] Files sent with this message"

/**
 * clawt_attachment_store:
 * @dir: the directory to keep attachments in
 * @path: a file to copy in
 * @error: (out) (optional): return location for a #GError
 *
 * Copies a file an agent named into the daemon's own keeping.
 *
 * The bytes are taken **at send time** rather than the path being passed
 * through.  A path only works when the client and the file are on the
 * same machine, and the failure when they are not looks like a broken
 * image rather than an unsupported configuration -- so a remote client
 * would silently show nothing.  Copying also means the agent may delete
 * or rewrite its own copy afterwards without changing what was sent.
 *
 * Returns: (transfer full) (nullable): an id naming the stored copy, or
 *   %NULL on failure
 */
gchar *clawt_attachment_store(const gchar  *dir,
                              const gchar  *path,
                              GError      **error);

/**
 * CLAWT_ATTACHMENT_MAX_MIB:
 *
 * #CLAWT_ATTACHMENT_MAX_BYTES in mebibytes, a plain literal because the
 * web client's page script spells it too.
 *
 * Since: 0.101.0
 */
#define CLAWT_ATTACHMENT_MAX_MIB 32

/**
 * CLAWT_ATTACHMENT_MAX_BYTES:
 *
 * The most one file sent with a message may hold, in either direction:
 * what an agent may attach, and what every client accepts and the daemon
 * takes.  The one definition of it (VENTURE #976); a client asks
 * clawt_attachment_check_size() when a file is picked.
 */
#define CLAWT_ATTACHMENT_MAX_BYTES (CLAWT_ATTACHMENT_MAX_MIB * 1024u * 1024u)

/**
 * clawt_attachment_check_size:
 * @name: (nullable): the file's name, for the message
 * @size: its size in bytes
 * @error: (out) (optional): return location for a #GError
 *
 * Whether a file may be sent with a message.  The refusal is a sentence
 * for the person who picked it: the file, its size and the limit.
 *
 * Returns: %TRUE when @size is within #CLAWT_ATTACHMENT_MAX_BYTES
 *
 * Since: 0.101.0
 */
gboolean clawt_attachment_check_size(const gchar  *name,
                                     guint64       size,
                                     GError      **error);

/**
 * clawt_attachment_load:
 * @file: the file somebody picked
 * @error: (out) (optional): return location for a #GError
 *
 * Reads a picked file, refusing one over the limit by its size before
 * any of it is read: a client that read first held a whole video in
 * memory to say it was too big.
 *
 * Blocking, for as long as the disk takes over at most
 * #CLAWT_ATTACHMENT_MAX_BYTES.
 *
 * Returns: (transfer full) (nullable): its contents, or %NULL
 *
 * Since: 0.101.0
 */
GBytes *clawt_attachment_load(GFile *file, GError **error);

/**
 * clawt_attachment_store_bytes:
 * @dir: the directory to keep attachments in
 * @name: the file's name
 * @bytes: its contents
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_attachment_store() for a file that is already in memory, so what
 * is kept is what was sent and not whatever is at a path by now.
 *
 * Blocking: call it from a worker for anything a loop is waiting on.
 *
 * Returns: (transfer full) (nullable): an id naming the stored copy, or
 *   %NULL on failure
 *
 * Since: 0.101.0
 */
gchar *clawt_attachment_store_bytes(const gchar  *dir,
                                    const gchar  *name,
                                    GBytes       *bytes,
                                    GError      **error);

/**
 * clawt_attachment_store_within:
 * @dir: the directory to keep attachments in
 * @root: the directory @path must be inside, canonically
 * @path: a file to copy in, absolute or relative to @root
 * @max_bytes: the most it may hold
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_attachment_store() for a path somebody else named (VENTURE #860):
 * an agent attaching a file to a message to its operator.  The file must
 * be a regular file inside @root with every link resolved, @path itself
 * is not followed if it is a link, the descriptor that is copied is
 * checked to still be inside @root, and it holds no more than
 * @max_bytes.  A path outside @root, one that is not there and one that
 * leads out are one answer, so the refusal says nothing about a file the
 * caller could not otherwise see.
 *
 * Blocking: call it from a worker for anything a loop is waiting on.
 *
 * Returns: (transfer full) (nullable): an id naming the stored copy, or
 *   %NULL on failure
 *
 * Since: 0.96.2
 */
gchar *clawt_attachment_store_within(const gchar  *dir,
                                     const gchar  *root,
                                     const gchar  *path,
                                     gsize         max_bytes,
                                     GError      **error);

/**
 * clawt_attachment_path:
 * @dir: the directory attachments are kept in
 * @id: an id from clawt_attachment_store()
 *
 * Where the stored copy is.
 *
 * @id comes off the wire, so it is checked rather than trusted: anything
 * but the characters an id is made of is refused, which is what stops a
 * request for `../../secrets/token` reading a file this was never meant
 * to serve.
 *
 * Returns: (transfer full) (nullable): the path, or %NULL if @id is not
 *   one of ours
 */
gchar *clawt_attachment_path(const gchar *dir, const gchar *id);

/**
 * clawt_attachment_name:
 * @id: an id from clawt_attachment_store()
 *
 * The original filename, which is carried in the id after the first "-".
 *
 * Returns: (transfer full) (nullable): the name, or %NULL if @id is not
 *   one of ours
 */
gchar *clawt_attachment_name(const gchar *id);

/**
 * CLAWT_ATTACHMENT_ORPHAN_SECONDS:
 *
 * How old a kept copy that no conversation names has to be before
 * clawt_attachment_sweep() removes it.  A copy is made before the message
 * that names it is sent, and a message may wait in a composer.
 */
#define CLAWT_ATTACHMENT_ORPHAN_SECONDS ((gint64)7 * 24 * 60 * 60)

/**
 * clawt_attachment_is_stored: (skip)
 * @dir: the directory attachments are kept in
 * @id: (nullable): what may be an id
 *
 * Returns: whether @id names a copy that is there
 */
gboolean clawt_attachment_is_stored(const gchar *dir, const gchar *id);

/**
 * clawt_attachment_delete: (skip)
 * @dir: the directory attachments are kept in
 * @id: an id from clawt_attachment_store()
 *
 * Removes one kept copy, and the thumbnails drawn of it.  Any message
 * that names it says so still, and shows the file as gone.
 *
 * Returns: whether there was one to remove
 */
gboolean clawt_attachment_delete(const gchar *dir, const gchar *id);

/**
 * clawt_attachment_same_file: (skip)
 * @stored: a file of the daemon's own
 * @other: a file somebody else may have written; not followed when it is
 *   a link
 *
 * Returns: whether both are ordinary files of the same bytes
 */
gboolean clawt_attachment_same_file(const gchar *stored, const gchar *other);

/**
 * clawt_attachment_names_match: (skip)
 * @id: an id from clawt_attachment_store()
 * @name: a file's name
 *
 * Returns: whether a file called @name would be stored under the name
 *   @id carries
 */
gboolean clawt_attachment_names_match(const gchar *id, const gchar *name);

/**
 * clawt_attachment_ids_of: (skip)
 * @dir: the directory attachments are kept in
 * @path: a file
 *
 * The kept copies of the file at @path: those stored under its name and
 * holding the same bytes.  A name alone is not enough, because two files
 * of one name are two files.
 *
 * Returns: (transfer full) (element-type utf8): their ids
 */
GPtrArray *clawt_attachment_ids_of(const gchar *dir, const gchar *path);

/**
 * clawt_attachment_keep_others: (skip)
 * @ids: (element-type utf8): ids from clawt_attachment_ids_of()
 * @transcripts: the directory every conversation's transcript is in
 * @path: the agent's file they are copies of
 *
 * Takes out of @ids the copies a conversation gives for another file than
 * the one at @path.  One file sent to two agents is stored twice, under
 * one name and with the same bytes, and deleting it from the first must
 * not take it from what was said to the second.  For a worker: it reads
 * the transcripts.
 */
void clawt_attachment_keep_others(GPtrArray   *ids,
                                  const gchar *transcripts,
                                  const gchar *path);

/**
 * clawt_attachment_sweep: (skip)
 * @dir: the directory attachments are kept in
 * @transcripts: the directory every conversation's transcript is in
 * @before: remove only copies last written before this Unix time
 * @error: return location for an error
 *
 * Removes the kept copies no transcript names, with their thumbnails.
 * Every transcript is read first, and one that cannot be read ends the
 * sweep with nothing removed: not knowing whether a file is still wanted
 * is not the same as nobody wanting it.  For a worker: it reads the
 * whole directory.
 *
 * Returns: how many copies were removed
 */
guint clawt_attachment_sweep(const gchar  *dir,
                             const gchar  *transcripts,
                             gint64        before,
                             GError      **error);

/**
 * clawt_attachment_block_new:
 * @body: (nullable): what the operator typed
 *
 * Starts the message an operator sends with files: @body, a blank line
 * when there is one, and the CLAWT_ATTACHMENT_MARKER line that tells the
 * agent how to open what follows.
 *
 * One copy of the block format for every client.  GTK, lrg and the web
 * client each wrote it by hand, and a client that spelled any part of
 * it differently -- the marker, the indentation, the `clawt:` prefix --
 * sends a message the others draw no previews for and the gallery
 * cannot index, with nothing to say why.
 *
 * Returns: (transfer full): the body so far; add each file with
 *   clawt_attachment_block_add() and free it with g_string_free()
 */
GString *clawt_attachment_block_new(const gchar *body);

/**
 * clawt_attachment_block_add:
 * @block: a block from clawt_attachment_block_new()
 * @name: the file's name
 * @host_path: (nullable): where `attachment.put` wrote it on the host
 * @path: (nullable): where the agent sees it (the container path for a
 *   container or VM agent)
 * @id: (nullable): the daemon's own copy, from `attachment.put`
 *
 * Names one saved file in the block:
 *
 * |[
 * - name
 *   /host/path
 *   (inside your container: /exchange/agent/name)
 *   clawt:<id>
 * ]|
 *
 * The host path comes first because an agent's own read tool runs on
 * the host even when its shell is in a container; the container line
 * appears only when @path differs from @host_path; the `clawt:` line
 * is what every client previews from and what `attachment.list` finds.
 */
void clawt_attachment_block_add(GString     *block,
                                const gchar *name,
                                const gchar *host_path,
                                const gchar *path,
                                const gchar *id);

/**
 * clawt_attachment_block_add_unsaved:
 * @block: a block from clawt_attachment_block_new()
 * @name: the file's name
 *
 * Names a file `attachment.put` refused, as "- name (could not be
 * saved)".  Listed rather than dropped: an agent told nothing about a
 * file it was meant to have answers as if it had been sent nothing,
 * and the operator never learns the upload failed.
 */
void clawt_attachment_block_add_unsaved(GString *block, const gchar *name);

/* ── Reading the block back, and a conversation's files ──────────── */

/**
 * ClawtAttachmentRef:
 * @daemon_copy: %TRUE for `clawt:<id>` (a copy the daemon keeps, fetched
 *   with `attachment.get`), %FALSE for a host path
 * @value: the id or the path
 * @name: (nullable): the item's name, from its "- name" line (or the
 *   basename of an old "- /path" item)
 *
 * One file an attachment block names.
 */
typedef struct {
    gboolean  daemon_copy;
    gchar    *value;
    gchar    *name;
} ClawtAttachmentRef;

/**
 * clawt_attachment_ref_free:
 * @ref: (nullable): a #ClawtAttachmentRef
 */
void clawt_attachment_ref_free(ClawtAttachmentRef *ref);

/**
 * clawt_attachment_refs_parse:
 * @body: (nullable): a message body
 *
 * The files a message's attachment block names, in order, one per item.
 *
 * The block is the list under #CLAWT_ATTACHMENT_MARKER: its "- " items
 * and their indented continuation lines.  Anything at the left margin
 * ends it, so a path an agent quotes further down does not count.  The
 * container path (in brackets) is skipped.  An operator's file is named
 * twice -- host path for the agent, `clawt:<id>` for the clients -- and
 * the id wins, because the path opens only on the daemon's machine.  An
 * older message with only a path (or a "- /path" item) gives the path.
 *
 * The one reader of the format: the libregnum previews, the web
 * client's previews and `attachment.list` all call it, so a block that
 * draws a preview is a block the gallery lists.
 *
 * Returns: (transfer full) (element-type ClawtAttachmentRef): the refs,
 *   possibly empty
 */
GPtrArray *clawt_attachment_refs_parse(const gchar *body);

/**
 * clawt_attachment_prose:
 * @body: (nullable): a message body
 *
 * @body with its attachment block taken out: the marker line and the
 * block's items, ended where clawt_attachment_refs_parse() ends it, so
 * a line written after the files is kept.
 *
 * Returns: (transfer full): the prose, trailing whitespace removed
 */
gchar *clawt_attachment_prose(const gchar *body);

/**
 * clawt_attachment_kind:
 * @name: (nullable): a file name
 *
 * What a file is, from its extension: "image", "pdf", "text" or
 * "other".  By name and not by content, because the clients choose how
 * to draw a tile before fetching any bytes; the daemon renders a
 * thumbnail only for "pdf" and "text", and a file that is not what its
 * name says simply fails to render.
 *
 * Returns: (transfer none): the kind; never %NULL
 */
const gchar *clawt_attachment_kind(const gchar *name);

/**
 * ClawtAttachmentItem:
 * @id: (nullable): the daemon's copy, when the block named one
 * @name: the file's name
 * @path: (nullable): the host path, when the block named no id
 * @kind: from clawt_attachment_kind()
 * @bytes: its size, or 0 when it is gone
 * @exists: whether the file is still there
 * @message: the id of the message that carried it
 * @sender: who sent that message
 * @ts: when, in seconds since the epoch
 *
 * One file in a conversation, as `attachment.list` answers it.
 */
typedef struct {
    gchar       *id;
    gchar       *name;
    gchar       *path;
    const gchar *kind;
    gint64       bytes;
    gboolean     exists;
    gchar       *message;
    gchar       *sender;
    gint64       ts;
} ClawtAttachmentItem;

/**
 * clawt_attachment_item_free:
 * @item: (nullable): a #ClawtAttachmentItem
 */
void clawt_attachment_item_free(ClawtAttachmentItem *item);

/**
 * clawt_attachment_list:
 * @dir: (nullable): the directory attachments are kept in
 * @messages: (element-type ClawtMessage): a room's history, oldest first
 *   (as clawt_room_get_history() returns it)
 *
 * Every file the conversation's messages carried, newest message first
 * and in block order within a message.
 *
 * Built from the transcript rather than from the attachment directory:
 * that directory is shared by every conversation and keeps no record of
 * which one a file came from, while the block in each message says
 * exactly that.  Whether each file still exists is checked as it is
 * listed, so a file deleted since it was sent is listed as gone rather
 * than offered to open.
 *
 * Returns: (transfer full) (element-type ClawtAttachmentItem): the items
 */
GPtrArray *clawt_attachment_list(const gchar *dir, GPtrArray *messages);

/**
 * CLAWT_ATTACHMENT_THUMB_MIN:
 *
 * The smallest thumbnail edge attachment.thumbnail draws, in pixels.
 */
#define CLAWT_ATTACHMENT_THUMB_MIN (16)

/**
 * CLAWT_ATTACHMENT_THUMB_MAX:
 *
 * The largest thumbnail edge attachment.thumbnail draws, in pixels.
 * The request comes off the wire; without a ceiling one frame could ask
 * the daemon for a gigapixel surface.
 */
#define CLAWT_ATTACHMENT_THUMB_MAX (512)

/**
 * CLAWT_ATTACHMENT_THUMB_DEFAULT:
 *
 * The edge used when a request names none.
 */
#define CLAWT_ATTACHMENT_THUMB_DEFAULT (256)

/**
 * clawt_attachment_thumbnail_size:
 * @requested: the size a request asked for, or 0 or less for the default
 *
 * Returns: @requested clamped to #CLAWT_ATTACHMENT_THUMB_MIN ..
 *   #CLAWT_ATTACHMENT_THUMB_MAX
 */
guint clawt_attachment_thumbnail_size(gint64 requested);

/**
 * clawt_attachment_can_render_pdf:
 *
 * Whether this build was made with poppler-glib (`CLAWT_HAVE_POPPLER`).
 *
 * Returns: %TRUE when PDF thumbnails can be drawn
 */
gboolean clawt_attachment_can_render_pdf(void);

/**
 * clawt_attachment_thumbnail:
 * @dir: the directory attachments are kept in
 * @id: an id from clawt_attachment_store() naming a PDF
 * @size: the longest edge wanted; clamped by
 *   clawt_attachment_thumbnail_size()
 * @width: (out) (optional): the PNG's width
 * @height: (out) (optional): the PNG's height
 * @error: (out) (optional): return location for a #GError
 *
 * The first page of a stored PDF as a PNG whose longer edge is @size.
 *
 * Only page 1 is ever drawn, and only into a surface no larger than
 * #CLAWT_ATTACHMENT_THUMB_MAX square: the file is untrusted input parsed
 * inside the daemon, so what it can cost is bounded.  The PNG is cached
 * as `<dir>/.thumbs/<id>.<size>.png` and served from there afterwards;
 * an id names immutable bytes, so the cache never goes stale.  An id
 * that is not one of ours is refused before anything is opened.
 *
 * Returns: (transfer full) (nullable): the PNG, or %NULL with @error set
 *   (%CLAWT_ERROR_NOT_SUPPORTED in a build without poppler)
 */
GBytes *clawt_attachment_thumbnail(const gchar  *dir,
                                   const gchar  *id,
                                   guint         size,
                                   guint        *width,
                                   guint        *height,
                                   GError      **error);

/**
 * clawt_attachment_text_head:
 * @dir: the directory attachments are kept in
 * @id: an id from clawt_attachment_store()
 * @lines: how many lines to return at most
 * @error: (out) (optional): return location for a #GError
 *
 * The first @lines lines of a stored text file, for a gallery tile.
 * At most 8 KiB is read and each line is cut at 160 characters; the
 * result is valid UTF-8 whatever the file held.
 *
 * Returns: (transfer full) (nullable): the text, or %NULL with @error
 *   set
 */
gchar *clawt_attachment_text_head(const gchar  *dir,
                                  const gchar  *id,
                                  guint         lines,
                                  GError      **error);

/**
 * clawt_attachment_room_agent:
 * @members: (nullable): a room's `members`, as `room.list` gives them
 *
 * Whose exchange directory a file sent to a room goes in: its one agent
 * member.  `attachment.put` writes into one agent's exchange, so a room
 * of two agents has no answer that would not hide the file from the
 * other, and a client offers no way to attach one there.
 *
 * Returns: (transfer full) (nullable): the agent, or %NULL when the room
 *   has none or more than one
 */
gchar *clawt_attachment_room_agent(JsonArray *members);

G_END_DECLS

#endif /* CLAWT_ATTACHMENT_H */
