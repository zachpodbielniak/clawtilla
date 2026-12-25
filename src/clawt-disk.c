/*
 * clawt-disk.c - How much disk a directory holds, and aging out scratch
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "clawtilla.h"
#include "clawt-walk.h"

/* A name fit for a log line: escaped, whatever bytes it holds. */
static gchar *
printable(
	const gchar *name
){
	return g_strescape(name != NULL ? name : "", NULL);
}

/* (device, inode) of a file with several links, as one hash key. */
typedef struct {
	dev_t dev;
	ino_t ino;
} InodeKey;

static guint
inode_hash(
	gconstpointer key
){
	const InodeKey *k = key;

	return (guint)(k->ino ^ (k->ino >> 32) ^ k->dev);
}

static gboolean
inode_equal(
	gconstpointer a,
	gconstpointer b
){
	const InodeKey *x = a;
	const InodeKey *y = b;

	return x->dev == y->dev && x->ino == y->ino;
}

/*
 * How many entries are looked at to measure one tree or to tell its age.
 * What is measured is an agent's to fill, a directory costs nothing, and
 * the answer is wanted some time (VENTURE #1030).
 */
#define MEASURE_ENTRIES (1000000)

typedef struct {
	dev_t        device;
	GHashTable  *seen;
	guint        skipped;
	guint        entries;
	guint64      total;
	const gchar *top;
} UsageWalk;

/*
 * By file descriptor: openat()/fstatat() on the raw names readdir()
 * gives, so nothing is ever decoded, and no path is rebuilt that a name
 * with a newline or invalid bytes could confuse.
 */
static ClawtWalkAnswer
on_usage_walk(
	ClawtWalk         *walk,
	ClawtWalkEvent     event,
	gint               dir,
	const gchar       *name,
	const struct stat *info,
	gint               errnum,
	gpointer           user_data
){
	UsageWalk *usage = user_data;

	(void)dir;

	if (event == CLAWT_WALK_LEFT)
		return CLAWT_WALK_NEXT;

	if (event != CLAWT_WALK_FOUND) {
		g_autofree gchar *where = printable(clawt_walk_get_where(walk));
		g_autofree gchar *shown = printable(name != NULL ? name : "");

		g_debug("disk usage: skipped %s/%s/%s: %s", usage->top, where, shown,
		        event == CLAWT_WALK_DEEP ? "it is too deep"
		                                 : g_strerror(errnum));
		usage->skipped++;
		return CLAWT_WALK_NEXT;
	}

	if (++usage->entries > MEASURE_ENTRIES) {
		g_debug("disk usage: %s has more than %d entries; the rest is not "
		        "counted", usage->top, MEASURE_ENTRIES);
		return CLAWT_WALK_STOP;
	}

	if (info->st_dev != usage->device)
		return CLAWT_WALK_NEXT;

	if (S_ISDIR(info->st_mode)) {
		usage->total += (guint64)info->st_blocks * 512;
		return CLAWT_WALK_ENTER;
	}

	/* A file with several links is counted once per walk. */
	if (info->st_nlink > 1) {
		InodeKey *key = g_new(InodeKey, 1);

		key->dev = info->st_dev;
		key->ino = info->st_ino;

		if (!g_hash_table_add(usage->seen, key))
			return CLAWT_WALK_NEXT;
	}

	usage->total += (guint64)info->st_blocks * 512;

	return CLAWT_WALK_NEXT;
}

/* clawt_disk_usage() of @path from @at: a name in a directory held open. */
static guint64
usage_from(
	gint         at,
	const gchar *path,
	guint       *out_skipped
){
	g_autoptr(GHashTable) seen = NULL;
	UsageWalk usage;
	struct stat st;
	gint fd;

	if (out_skipped != NULL)
		*out_skipped = 0;

	if (fstatat(at, path, &st, AT_SYMLINK_NOFOLLOW) != 0)
		return 0;

	if (!S_ISDIR(st.st_mode))
		return (guint64)st.st_blocks * 512;

	fd = openat(at, path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		if (out_skipped != NULL)
			*out_skipped = 1;
		return (guint64)st.st_blocks * 512;
	}

	seen = g_hash_table_new_full(inode_hash, inode_equal, g_free, NULL);
	usage.device = st.st_dev;
	usage.seen = seen;
	usage.skipped = 0;
	usage.entries = 0;
	usage.total = (guint64)st.st_blocks * 512;
	usage.top = path;

	if (!clawt_walk(fd, on_usage_walk, &usage))
		usage.skipped++;

	if (out_skipped != NULL)
		*out_skipped = usage.skipped;

	return usage.total;
}

guint64
clawt_disk_usage(
	const gchar *path,
	guint       *out_skipped
){
	if (out_skipped != NULL)
		*out_skipped = 0;

	g_return_val_if_fail(path != NULL, 0);

	return usage_from(AT_FDCWD, path, out_skipped);
}

typedef struct {
	gint64 newest;
	gint64 stop_after;
	guint  entries;
} NewestWalk;

/* The newest mtime of what is found, stopping once past @stop_after. */
static ClawtWalkAnswer
on_newest_walk(
	ClawtWalk         *walk,
	ClawtWalkEvent     event,
	gint               dir,
	const gchar       *name,
	const struct stat *info,
	gint               errnum,
	gpointer           user_data
){
	NewestWalk *newest = user_data;

	(void)walk;
	(void)dir;
	(void)name;
	(void)errnum;

	if (event != CLAWT_WALK_FOUND)
		return CLAWT_WALK_NEXT;

	if (++newest->entries > MEASURE_ENTRIES)
		return CLAWT_WALK_STOP;

	if ((gint64)info->st_mtime > newest->newest)
		newest->newest = (gint64)info->st_mtime;

	if (newest->stop_after > 0 && newest->newest > newest->stop_after)
		return CLAWT_WALK_STOP;

	return S_ISDIR(info->st_mode) ? CLAWT_WALK_ENTER : CLAWT_WALK_NEXT;
}

/* clawt_disk_newest_mtime() of @path from @at. */
static gint64
newest_from(
	gint         at,
	const gchar *path,
	gint64       stop_after
){
	NewestWalk newest;
	struct stat st;
	gint fd;

	if (fstatat(at, path, &st, AT_SYMLINK_NOFOLLOW) != 0)
		return 0;

	if (!S_ISDIR(st.st_mode) ||
	    (stop_after > 0 && (gint64)st.st_mtime > stop_after))
		return (gint64)st.st_mtime;

	fd = openat(at, path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return (gint64)st.st_mtime;

	newest.newest = (gint64)st.st_mtime;
	newest.stop_after = stop_after;
	newest.entries = 0;
	clawt_walk(fd, on_newest_walk, &newest);

	return newest.newest;
}

gint64
clawt_disk_newest_mtime(
	const gchar *path,
	gint64       stop_after
){
	g_return_val_if_fail(path != NULL, 0);

	return newest_from(AT_FDCWD, path, stop_after);
}

gboolean
clawt_disk_age_out(
	const gchar *dir,
	gint64       cutoff,
	guint64     *out_freed,
	guint       *out_removed,
	guint       *out_skipped
){
	DIR *handle;
	gint fd;
	struct dirent *entry;
	guint64 freed = 0;
	guint removed = 0;
	guint skipped = 0;

	if (out_freed != NULL)
		*out_freed = 0;
	if (out_removed != NULL)
		*out_removed = 0;
	if (out_skipped != NULL)
		*out_skipped = 0;

	g_return_val_if_fail(dir != NULL, FALSE);

	/*
	 * The directory is in a workspace, and what runs in the container
	 * can put a link to anywhere in its place.  It is opened without
	 * following one, and everything below is done from that descriptor:
	 * no name is looked up from the top again.
	 */
	fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		if (errno == ELOOP || errno == ENOTDIR)
			g_message("tmp sweep: %s is a link or not a directory; nothing "
			          "is removed there", dir);
		return FALSE;
	}

	handle = fdopendir(fd);
	if (handle == NULL) {
		close(fd);
		return FALSE;
	}

	while ((entry = readdir(handle)) != NULL) {
		g_autofree gchar *name = NULL;
		g_autofree gchar *shown = NULL;
		g_autoptr(GError) error = NULL;
		guint64 size;
		guint unread = 0;

		if (strcmp(entry->d_name, ".") == 0 ||
		    strcmp(entry->d_name, "..") == 0)
			continue;

		/* Anything touched since the cutoff keeps the whole entry. */
		if (newest_from(fd, entry->d_name, cutoff) > cutoff)
			continue;

		size = usage_from(fd, entry->d_name, &unread);

		name = printable(entry->d_name);
		shown = g_strconcat(dir, "/", name, NULL);

		if (!clawt_beneath_remove_at(fd, entry->d_name, shown, &error)) {
			g_message("tmp sweep: kept %s: %s", shown, error->message);
			skipped++;

			/* Some of it may have gone; what is left is measured. */
			{
				guint64 left = usage_from(fd, entry->d_name, NULL);

				if (left < size)
					freed += size - left;
			}
			continue;
		}

		freed += size;
		removed++;
	}

	closedir(handle);

	if (out_freed != NULL)
		*out_freed = freed;
	if (out_removed != NULL)
		*out_removed = removed;
	if (out_skipped != NULL)
		*out_skipped = skipped;

	return TRUE;
}

gchar *
clawt_disk_format_mib(
	guint64 bytes
){
	const guint64 mib = 1024 * 1024;

	if (bytes >= 1024 * mib)
		return g_strdup_printf("%.1f GiB",
		                       (gdouble)bytes / (gdouble)(1024 * mib));

	return g_strdup_printf("%" G_GUINT64_FORMAT " MiB",
	                       (bytes + mib / 2) / mib);
}

/*
 * The in-machine sweep, in POSIX sh so it runs in any image: no -quit,
 * no -newermt, no bash.  $1 is the age in minutes.  The X11 and ICE
 * directories hold sockets a desktop needs and are never touched.
 */
static const gchar GUEST_AGE_OUT_SCRIPT[] =
	"cd /tmp 2>/dev/null || { echo 'freed 0 0 0'; exit 0; }\n"
	"freed=0; n=0; failed=0\n"
	"for e in * .[!.]* ..?*; do\n"
	"  [ -e \"$e\" ] || [ -L \"$e\" ] || continue\n"
	"  case \"$e\" in\n"
	"    .X11-unix|.ICE-unix|.XIM-unix|.font-unix|.Test-unix) continue ;;\n"
	"  esac\n"
	"  recent=$(find \"$e\" -mmin -\"$1\" 2>/dev/null | head -n 1)\n"
	"  [ -n \"$recent\" ] && continue\n"
	"  kb=$(du -sk -- \"$e\" 2>/dev/null | cut -f1)\n"
	"  if rm -rf -- \"$e\" 2>/dev/null; then\n"
	"    freed=$((freed + ${kb:-0})); n=$((n + 1))\n"
	"  else\n"
	"    failed=$((failed + 1))\n"
	"  fi\n"
	"done\n"
	"echo \"freed $freed $n $failed\"\n";

GStrv
clawt_disk_guest_age_out_argv(
	gint64 cutoff_minutes
){
	GStrvBuilder *builder = g_strv_builder_new();
	g_autofree gchar *minutes = g_strdup_printf(
		"%" G_GINT64_FORMAT, MAX(cutoff_minutes, 1));
	GStrv argv;

	g_strv_builder_add(builder, "sh");
	g_strv_builder_add(builder, "-c");
	g_strv_builder_add(builder, GUEST_AGE_OUT_SCRIPT);
	g_strv_builder_add(builder, "clawtilla-tmp-sweep");
	g_strv_builder_add(builder, minutes);
	argv = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);

	return argv;
}

gboolean
clawt_disk_parse_guest_age_out(
	const gchar *output,
	guint64     *out_freed,
	guint       *out_removed,
	guint       *out_failed
){
	const gchar *line;
	guint64 kib = 0;
	guint removed = 0;
	guint failed = 0;

	if (output == NULL)
		return FALSE;

	line = strstr(output, "freed ");
	if (line == NULL ||
	    sscanf(line, "freed %" G_GUINT64_FORMAT " %u %u", &kib, &removed,
	           &failed) != 3)
		return FALSE;

	if (out_freed != NULL)
		*out_freed = kib * 1024;
	if (out_removed != NULL)
		*out_removed = removed;
	if (out_failed != NULL)
		*out_failed = failed;

	return TRUE;
}
