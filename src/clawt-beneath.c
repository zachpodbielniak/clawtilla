/*
 * clawt-beneath.c - Files in a directory somebody else can write
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Everything works from descriptors.  A path checked and then opened by
 * name is two questions, and whoever owns the directory can change the
 * answer between them; a component opened from the descriptor of the one
 * before it, and a file judged by its own descriptor, is one.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* renameat2() */
#endif

#include "clawtilla.h"
#include "clawt-walk.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ── Refusals ────────────────────────────────────────────────────── */

static void
set_errno(GError **error, gint saved, const gchar *what, const gchar *path)
{
	g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved),
	            "could not %s %s: %s", what, path, g_strerror(saved));
}

static void
set_link(GError **error, const gchar *path, const gchar *name)
{
	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
	            "%s was not touched: %s in it is a link, and clawtilla "
	            "follows none in a directory this agent's sandbox can "
	            "write", path, name);
}

static const gchar *
kind_of(mode_t mode)
{
	if (S_ISDIR(mode))
		return "a directory";
	if (S_ISFIFO(mode))
		return "a FIFO";
	if (S_ISSOCK(mode))
		return "a socket";
	if (S_ISLNK(mode))
		return "a link";

	return "a device";
}

/* Whether @name in @dir is a link itself. */
static gboolean
is_link(gint dir, const gchar *name)
{
	struct stat st;

	return fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
	       S_ISLNK(st.st_mode);
}

/* ── From a path to a directory and a name ───────────────────────── */

/*
 * The components of @path below @root.  An absolute path has to be
 * spelled under @root, as every caller builds it; what @root resolves to
 * is accepted as well, since the caller may have asked realpath() once
 * already.  A ".." is refused rather than resolved: nothing here needs
 * one, and it is the one component O_NOFOLLOW has no opinion about.
 */
static GPtrArray *
components(const gchar *root, const gchar *path, GError **error)
{
	g_autoptr(GPtrArray) out = g_ptr_array_new_with_free_func(g_free);
	g_auto(GStrv) parts = NULL;
	const gchar *rest = path;
	guint i;

	if (path != NULL && g_path_is_absolute(path)) {
		gsize length = strlen(root);

		while (length > 1 && root[length - 1] == '/')
			length--;

		if (strncmp(path, root, length) == 0 &&
		    (path[length] == '/' || path[length] == '\0' || length == 1)) {
			rest = path + length;
		} else {
			g_autofree gchar *real = g_canonicalize_filename(root, "/");
			char *resolved = realpath(root, NULL);

			if (resolved != NULL) {
				g_free(real);
				real = g_strdup(resolved);
				free(resolved);
			}

			length = strlen(real);
			if (strncmp(path, real, length) != 0 ||
			    (path[length] != '/' && path[length] != '\0')) {
				g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
				            "%s is not in %s", path, root);
				return NULL;
			}
			rest = path + length;
		}
	}

	parts = g_strsplit(rest != NULL ? rest : "", "/", -1);

	for (i = 0; parts[i] != NULL; i++) {
		if (*parts[i] == '\0' || g_strcmp0(parts[i], ".") == 0)
			continue;

		if (g_strcmp0(parts[i], "..") == 0) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
			            "%s goes up out of its own directory", path);
			return NULL;
		}

		g_ptr_array_add(out, g_strdup(parts[i]));
	}

	return g_steal_pointer(&out);
}

/*
 * A descriptor for the first @count of @parts below @root, making what is
 * missing with @make_mode when that is not 0.
 */
static gint
walk(const gchar *root, GPtrArray *parts, guint count, gboolean follow,
     gint make_mode, const gchar *path, GError **error)
{
	gint dir;
	guint i;

	/* @root was named by the configuration, link or not. */
	do {
		dir = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	} while (dir < 0 && errno == EINTR);

	if (dir < 0) {
		set_errno(error, errno, "open", root);
		return -1;
	}

	for (i = 0; i < count; i++) {
		const gchar *name = g_ptr_array_index(parts, i);
		gint flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC |
		             (follow ? 0 : O_NOFOLLOW);
		gint next;
		gint saved;

		do {
			next = openat(dir, name, flags);
		} while (next < 0 && errno == EINTR);

		if (next < 0 && errno == ENOENT && make_mode != 0 &&
		    (mkdirat(dir, name, (mode_t)make_mode) == 0 ||
		     errno == EEXIST))
			next = openat(dir, name, flags);

		if (next < 0) {
			saved = errno;

			/* A link is ELOOP, or ENOTDIR for not being a directory. */
			if (!follow && (saved == ELOOP || saved == ENOTDIR) &&
			    is_link(dir, name))
				set_link(error, path, name);
			else
				set_errno(error, saved, "open", path);

			close(dir);
			return -1;
		}

		close(dir);
		dir = next;
	}

	return dir;
}

/*
 * The directory @path is in, open, and @path's own name in @name.  -1
 * with @error set otherwise.
 */
static gint
open_parent(const gchar *root, const gchar *path, gboolean follow,
            gchar **name, GError **error)
{
	g_autoptr(GPtrArray) parts = components(root, path, error);
	gint dir;

	if (parts == NULL)
		return -1;

	if (parts->len == 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "%s is the directory itself", path);
		return -1;
	}

	dir = walk(root, parts, parts->len - 1, follow, 0, path, error);
	if (dir >= 0)
		*name = g_strdup(g_ptr_array_index(parts, parts->len - 1));

	return dir;
}

/* ── Opening and reading ─────────────────────────────────────────── */

/*
 * @name in @dir, open for reading and judged by its own descriptor.
 * O_NONBLOCK so that a FIFO answers at once instead of waiting for a
 * writer that never comes; it changes nothing for a regular file.
 */
static gint
open_file(gint dir, const gchar *name, gboolean follow, const gchar *path,
          struct stat *st, GError **error)
{
	gint flags = O_RDONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC |
	             (follow ? 0 : O_NOFOLLOW);
	gint fd;

	do {
		fd = openat(dir, name, flags);
	} while (fd < 0 && errno == EINTR);

	if (fd < 0) {
		gint saved = errno;

		if (saved == ELOOP && !follow && is_link(dir, name))
			set_link(error, path, name);
		else if (saved == ENXIO)
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
			            "%s was not touched: it is not a regular file",
			            path);
		else
			set_errno(error, saved, "read", path);
		return -1;
	}

	if (fstat(fd, st) != 0) {
		set_errno(error, errno, "read", path);
		close(fd);
		return -1;
	}

	if (!S_ISREG(st->st_mode)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
		            "%s was not touched: it is %s, not a regular file",
		            path, kind_of(st->st_mode));
		close(fd);
		return -1;
	}

	/*
	 * A second name is a file that is also somewhere else.  0 is one that
	 * was removed between the open and here, which is nobody's any more.
	 */
	if (!follow && st->st_nlink > 1) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
		            "%s was not touched: it has %u names (hard links), so "
		            "it is also a file somewhere else; copy it in place",
		            path, (guint)st->st_nlink);
		close(fd);
		return -1;
	}

	return fd;
}

static gboolean
read_all(gint fd, const struct stat *st, gsize max_bytes, const gchar *path,
         gchar **contents, gsize *length, GError **error)
{
	g_autoptr(GString) data = NULL;
	gchar chunk[65536];

	if (st->st_size > 0 && (guint64)st->st_size > max_bytes) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
		            "%s was not read: it is %" G_GINT64_FORMAT " bytes and "
		            "the most read of it is %" G_GSIZE_FORMAT, path,
		            (gint64)st->st_size, max_bytes);
		return FALSE;
	}

	data = g_string_sized_new((gsize)st->st_size + 1);

	for (;;) {
		gssize got = read(fd, chunk, sizeof chunk);

		if (got < 0 && errno == EINTR)
			continue;
		if (got < 0) {
			set_errno(error, errno, "read", path);
			return FALSE;
		}
		if (got == 0)
			break;

		/* It can be growing while it is read. */
		if ((gsize)got > max_bytes - data->len) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
			            "%s was not read: it grew past %" G_GSIZE_FORMAT
			            " bytes", path, max_bytes);
			return FALSE;
		}
		g_string_append_len(data, chunk, got);
	}

	if (length != NULL)
		*length = data->len;
	*contents = g_string_free(g_steal_pointer(&data), FALSE);

	return TRUE;
}

gint
clawt_beneath_open_dir(const gchar *root, const gchar *path, gboolean follow,
                       GError **error)
{
	g_autoptr(GPtrArray) parts = NULL;

	g_return_val_if_fail(root != NULL, -1);

	parts = components(root, path, error);
	if (parts == NULL)
		return -1;

	return walk(root, parts, parts->len, follow, 0,
	            path != NULL ? path : root, error);
}

gint
clawt_beneath_open(const gchar *root, const gchar *path, gboolean follow,
                   gint64 *out_size, GError **error)
{
	g_autofree gchar *name = NULL;
	struct stat st;
	gint dir;
	gint fd;

	g_return_val_if_fail(root != NULL, -1);
	g_return_val_if_fail(path != NULL, -1);

	dir = open_parent(root, path, follow, &name, error);
	if (dir < 0)
		return -1;

	fd = open_file(dir, name, follow, path, &st, error);
	close(dir);

	if (fd >= 0 && out_size != NULL)
		*out_size = (gint64)st.st_size;

	return fd;
}

gboolean
clawt_beneath_read(const gchar *root, const gchar *path, gboolean follow,
                   gsize max_bytes, gchar **contents, gsize *length,
                   GError **error)
{
	g_autofree gchar *name = NULL;
	struct stat st;
	gboolean ok;
	gint dir;
	gint fd;

	g_return_val_if_fail(root != NULL, FALSE);
	g_return_val_if_fail(path != NULL, FALSE);
	g_return_val_if_fail(contents != NULL, FALSE);

	*contents = NULL;
	if (length != NULL)
		*length = 0;

	dir = open_parent(root, path, follow, &name, error);
	if (dir < 0)
		return FALSE;

	fd = open_file(dir, name, follow, path, &st, error);
	close(dir);
	if (fd < 0)
		return FALSE;

	ok = read_all(fd, &st, max_bytes, path, contents, length, error);
	close(fd);

	return ok;
}

/* The links on the way to a file before it is a loop (the kernel's 40). */
#define LINKS_MAX (40)

/* @rest with its "." and ".." taken by text, or NULL when that climbs out. */
static gchar *
tidy(const gchar *rest)
{
	static const gchar top[] = "/below/";
	g_autofree gchar *whole = g_strconcat(top, rest, NULL);
	g_autofree gchar *plain = g_canonicalize_filename(whole, "/");

	return g_str_has_prefix(plain, top) ? g_strdup(plain + strlen(top)) : NULL;
}

/*
 * What of @path is below @root, or NULL when it never goes through it.
 *
 * Walked one name at a time as the kernel would, since any of them can be
 * a link that leads into @root: the operator's own `faces/kudu.png` may be
 * a link to a picture in the workspace, and from there on the names are
 * the agent's.  Each directory is known by device and inode, not by
 * spelling: a workspace reached through a link to it is still the
 * directory the agent writes in.
 */
static gchar *
part_below(const gchar *root, const gchar *path)
{
	g_autofree gchar *at = g_strdup("/");
	g_autofree gchar *rest = NULL;
	struct stat wanted;
	guint links = 0;

	if (stat(root, &wanted) != 0)
		return NULL;

	rest = g_path_is_absolute(path) ? g_strdup(path)
	                                : g_canonicalize_filename(path, NULL);

	for (;;) {
		g_autofree gchar *name = NULL;
		g_autofree gchar *next = NULL;
		g_autofree gchar *target = NULL;
		const gchar *from = rest + strspn(rest, "/");
		gsize length = strcspn(from, "/");
		struct stat st;

		if (length == 0)
			return NULL;

		if (stat(at, &st) == 0 && st.st_dev == wanted.st_dev &&
		    st.st_ino == wanted.st_ino) {
			gchar *below = tidy(from);

			if (below != NULL)
				return below;
		}

		name = g_strndup(from, length);
		{
			gchar *left = g_strdup(from + length);

			g_free(rest);
			rest = left;
		}

		if (strcmp(name, ".") == 0)
			continue;

		/* @at has no link left in it, so its parent is its text's. */
		if (strcmp(name, "..") == 0) {
			next = g_path_get_dirname(at);
		} else {
			next = g_build_filename(at, name, NULL);
			target = g_file_read_link(next, NULL);
		}

		if (target != NULL) {
			gchar *joined;

			if (++links > LINKS_MAX)
				return NULL;

			joined = g_strconcat(target, "/", rest, NULL);
			g_free(rest);
			rest = joined;

			if (g_path_is_absolute(target)) {
				g_free(at);
				at = g_strdup("/");
			}
			continue;
		}

		g_free(at);
		at = g_steal_pointer(&next);
	}
}

gboolean
clawt_beneath_read_named(const gchar *root, const gchar *path, gboolean follow,
                         gsize max_bytes, gchar **contents, gsize *length,
                         GError **error)
{
	g_autofree gchar *below = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *name = NULL;

	g_return_val_if_fail(path != NULL, FALSE);
	g_return_val_if_fail(contents != NULL, FALSE);

	below = root != NULL ? part_below(root, path) : NULL;
	if (below != NULL)
		return clawt_beneath_read(root, below, follow, max_bytes, contents,
		                          length, error);

	dir = g_path_get_dirname(path);
	name = g_path_get_basename(path);

	return clawt_beneath_read(dir, name, TRUE, max_bytes, contents, length,
	                          error);
}

gboolean
clawt_beneath_exists(const gchar *root, const gchar *path, gboolean follow)
{
	g_autofree gchar *name = NULL;
	struct stat st;
	gboolean there;
	gint dir;

	g_return_val_if_fail(root != NULL, FALSE);
	g_return_val_if_fail(path != NULL, FALSE);

	dir = open_parent(root, path, follow, &name, NULL);
	if (dir < 0)
		return FALSE;

	there = fstatat(dir, name, &st,
	                follow ? 0 : AT_SYMLINK_NOFOLLOW) == 0;
	close(dir);

	return there;
}

/* ── Writing ─────────────────────────────────────────────────────── */

gboolean
clawt_beneath_mkdir(const gchar *root, const gchar *path, gboolean follow,
                    gint mode, GError **error)
{
	g_autoptr(GPtrArray) parts = NULL;
	gboolean ok;
	gint dir;

	g_return_val_if_fail(root != NULL, FALSE);
	g_return_val_if_fail(path != NULL, FALSE);
	g_return_val_if_fail(mode != 0, FALSE);

	parts = components(root, path, error);
	if (parts == NULL)
		return FALSE;

	dir = walk(root, parts, parts->len, follow, mode, path, error);
	if (dir < 0)
		return FALSE;

	/* Set again, since mkdirat() asks the umask (clawt_ensure_dir()). */
	ok = fchmod(dir, (mode_t)mode) == 0;
	if (!ok)
		set_errno(error, errno, "set the mode of", path);
	close(dir);

	return ok;
}

/*
 * The contents in a new file beside @name, called `<name>.tmp-XXXXXX` as
 * every atomic write in the tree calls its own.  NULL with @error set, or
 * the temporary's name.
 */
static gchar *
write_temporary(gint dir, const gchar *name, const gchar *contents,
                gsize length, gint mode, const gchar *path, GError **error)
{
	static const gchar letters[] =
		"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
	g_autofree gchar *tmp = NULL;
	gsize done = 0;
	gint fd = -1;
	gint saved = 0;
	guint attempt;

	for (attempt = 0; fd < 0 && attempt < 100; attempt++) {
		gchar suffix[7];
		guint i;

		for (i = 0; i < 6; i++)
			suffix[i] = letters[g_random_int_range(
				0, (gint32)(sizeof letters - 1))];
		suffix[6] = '\0';

		g_free(tmp);
		tmp = g_strconcat(name, ".tmp-", suffix, NULL);
		fd = openat(dir, tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
		            O_CLOEXEC, 0600);
		saved = errno;
		if (fd < 0 && saved != EEXIST && saved != EINTR)
			break;
	}

	if (fd < 0) {
		set_errno(error, saved, "create", path);
		return NULL;
	}

	while (done < length) {
		gssize n = write(fd, contents + done, length - done);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			saved = errno;
			break;
		}
		done += (gsize)n;
	}

	if (done == length && fchmod(fd, (mode_t)mode) != 0) {
		saved = errno;
		done = length + 1;
	}

	if (close(fd) != 0 && done == length) {
		saved = errno;
		done = length + 1;
	}

	if (done != length) {
		unlinkat(dir, tmp, 0);
		set_errno(error, saved, "write", path);
		return NULL;
	}

	return g_steal_pointer(&tmp);
}

gboolean
clawt_beneath_write(const gchar *root, const gchar *path, gboolean follow,
                    const gchar *contents, gssize length, gint mode,
                    GError **error)
{
	g_autofree gchar *name = NULL;
	g_autofree gchar *tmp = NULL;
	gboolean ok = FALSE;
	gint dir;

	g_return_val_if_fail(root != NULL, FALSE);
	g_return_val_if_fail(path != NULL, FALSE);
	g_return_val_if_fail(contents != NULL, FALSE);

	dir = open_parent(root, path, follow, &name, error);
	if (dir < 0)
		return FALSE;

	tmp = write_temporary(dir, name, contents,
	                      length < 0 ? strlen(contents) : (gsize)length,
	                      mode, path, error);

	if (tmp != NULL) {
		ok = renameat(dir, tmp, dir, name) == 0;
		if (!ok) {
			set_errno(error, errno, "replace", path);
			unlinkat(dir, tmp, 0);
		}
	}

	close(dir);
	return ok;
}

/*
 * Gives @tmp the name @name, refused when the name is taken, where a
 * plain rename replaces it.  %TRUE leaves nothing at @tmp to remove, or
 * @linked set and @tmp a second name that is.
 *
 * Not a linkat() and an unlink() first: between the two the file has two
 * names, which every reader here refuses, and a daemon that ended there
 * would have left it so for good.  Only a file system without
 * RENAME_NOREPLACE gets that.
 */
static gboolean
name_new(gint dir, const gchar *tmp, const gchar *name, const gchar *path,
         gboolean *linked, GError **error)
{
	gint saved;

	*linked = FALSE;

	if (renameat2(dir, tmp, dir, name, RENAME_NOREPLACE) == 0)
		return TRUE;

	saved = errno;

	if (saved == EINVAL || saved == ENOSYS) {
		if (linkat(dir, tmp, dir, name, 0) == 0) {
			*linked = TRUE;
			return TRUE;
		}
		saved = errno;
	}

	if (saved == EEXIST)
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS,
		            "%s already exists", path);
	else
		set_errno(error, saved, "create", path);

	return FALSE;
}

gboolean
clawt_beneath_write_new(const gchar *root, const gchar *path, gboolean follow,
                        const gchar *contents, gssize length, gint mode,
                        GError **error)
{
	g_autofree gchar *name = NULL;
	g_autofree gchar *tmp = NULL;
	gboolean linked = FALSE;
	gboolean ok = FALSE;
	gint dir;

	g_return_val_if_fail(root != NULL, FALSE);
	g_return_val_if_fail(path != NULL, FALSE);
	g_return_val_if_fail(contents != NULL, FALSE);

	dir = open_parent(root, path, follow, &name, error);
	if (dir < 0)
		return FALSE;

	tmp = write_temporary(dir, name, contents,
	                      length < 0 ? strlen(contents) : (gsize)length,
	                      mode, path, error);

	if (tmp != NULL) {
		ok = name_new(dir, tmp, name, path, &linked, error);

		if (!ok || linked)
			unlinkat(dir, tmp, 0);
	}

	close(dir);
	return ok;
}

/* The same bytes at @name still, read as late as possible. */
static gboolean
still_holds(gint dir, const gchar *name, gboolean follow, const gchar *path,
            const gchar *expected)
{
	g_autofree gchar *now = NULL;
	struct stat st;
	gboolean same;
	gint fd;

	fd = open_file(dir, name, follow, path, &st, NULL);
	if (fd < 0)
		return FALSE;

	same = read_all(fd, &st, strlen(expected) + 1, path, &now, NULL, NULL) &&
	       strcmp(now, expected) == 0;
	close(fd);

	return same;
}

gboolean
clawt_beneath_write_if_unchanged(const gchar *root, const gchar *path,
                                 gboolean follow, const gchar *expected,
                                 const gchar *contents, gint mode,
                                 GError **error)
{
	g_autofree gchar *name = NULL;
	g_autofree gchar *tmp = NULL;
	gboolean ok = FALSE;
	gboolean linked = FALSE;
	gint dir;

	g_return_val_if_fail(root != NULL, FALSE);
	g_return_val_if_fail(path != NULL, FALSE);
	g_return_val_if_fail(contents != NULL, FALSE);

	dir = open_parent(root, path, follow, &name, error);
	if (dir < 0)
		return FALSE;

	tmp = write_temporary(dir, name, contents, strlen(contents), mode, path,
	                      error);
	if (tmp == NULL)
		goto out;

	if (expected != NULL) {
		if (!still_holds(dir, name, follow, path, expected)) {
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG,
			            "%s changed while it was being rewritten; left as "
			            "it is", path);
		} else if (renameat(dir, tmp, dir, name) != 0) {
			set_errno(error, errno, "replace", path);
		} else {
			ok = TRUE;
			g_clear_pointer(&tmp, g_free);
		}
		goto out;
	}

	ok = name_new(dir, tmp, name, path, &linked, error);
	if (ok && !linked)
		g_clear_pointer(&tmp, g_free);

out:
	if (tmp != NULL)
		unlinkat(dir, tmp, 0);
	close(dir);
	return ok;
}

gboolean
clawt_beneath_remove(const gchar *root, const gchar *path, gboolean follow,
                     GError **error)
{
	g_autofree gchar *name = NULL;
	g_autoptr(GError) local = NULL;
	gboolean ok;
	gint dir;

	g_return_val_if_fail(root != NULL, FALSE);
	g_return_val_if_fail(path != NULL, FALSE);

	dir = open_parent(root, path, follow, &name, &local);
	if (dir < 0) {
		if (g_error_matches(local, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
			return TRUE;
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}

	ok = unlinkat(dir, name, 0) == 0 || errno == ENOENT;
	if (!ok)
		set_errno(error, errno, "remove", path);
	close(dir);

	return ok;
}

gboolean
clawt_beneath_rename(const gchar *root, const gchar *from, const gchar *to,
                     gboolean follow, GError **error)
{
	g_autofree gchar *old_name = NULL;
	g_autofree gchar *new_name = NULL;
	gboolean ok;
	gint old_dir;
	gint new_dir;

	g_return_val_if_fail(root != NULL, FALSE);
	g_return_val_if_fail(from != NULL && to != NULL, FALSE);

	old_dir = open_parent(root, from, follow, &old_name, error);
	if (old_dir < 0)
		return FALSE;

	new_dir = open_parent(root, to, follow, &new_name, error);
	if (new_dir < 0) {
		close(old_dir);
		return FALSE;
	}

	ok = renameat(old_dir, old_name, new_dir, new_name) == 0;
	if (!ok)
		set_errno(error, errno, "rename", from);

	close(new_dir);
	close(old_dir);

	return ok;
}

/* ── Removing a tree ─────────────────────────────────────────────── */

typedef struct {
	const gchar  *shown;    /* what the top is called */
	gint          refused;  /* why the entry now entered was not unlinked */
	guint64       moves;    /* directories moved up to the top so far */
	guint64       gone;     /* entries removed so far */
	guint         left;     /* of this pass, directories left where they are */
	GError       *why;      /* why the first of them was */
	GError      **error;
} RemoveWalk;

/*
 * How often the top is gone through again before it is given up: each time
 * takes CLAWT_WALK_LEVELS off the depth, so this is deeper than anything
 * but a tree somebody is adding to meanwhile.
 */
#define REMOVE_PASSES_MAX (20000)

/* @name where the walk is, escaped: a name can hold any bytes but two. */
static gchar *
shown_below(ClawtWalk *walk, const gchar *shown, const gchar *name)
{
	g_autofree gchar *where = g_strescape(clawt_walk_get_where(walk), NULL);
	g_autofree gchar *escaped = g_strescape(name, NULL);

	return g_strconcat(shown, "/", where, *where != '\0' ? "/" : "",
	                   escaped, NULL);
}

/*
 * A directory as deep as the walk goes: moved to the top of the tree that
 * is being removed, where the next pass finds it, so that nothing has to
 * climb back out of it.  It stays inside that tree all the time, so a
 * removal that is cut short leaves nothing elsewhere.  The rename works on
 * names in two directories held open and follows nothing; whatever has
 * been put at @name meanwhile is in the tree too, and goes with it.
 */
static gboolean
move_to_top(ClawtWalk *walk, RemoveWalk *remove, gint dir, const gchar *name)
{
	guint tries;

	if (unlinkat(dir, name, AT_REMOVEDIR) == 0 || errno == ENOENT) {
		remove->gone++;
		return TRUE;
	}

	for (tries = 0; tries < 100; tries++) {
		g_autofree gchar *up = g_strdup_printf(
			".clawt-removing-%08x-%" G_GUINT64_FORMAT, g_random_int(),
			remove->moves);

		if (renameat(dir, name, clawt_walk_get_top(walk), up) == 0) {
			remove->moves++;
			return TRUE;
		}
		if (errno == ENOENT)
			return TRUE;
		if (errno != EEXIST && errno != ENOTEMPTY && errno != ENOTDIR)
			return FALSE;
	}

	return FALSE;
}

static ClawtWalkAnswer
on_remove_walk(ClawtWalk *walk, ClawtWalkEvent event, gint dir,
               const gchar *name, const struct stat *info, gint errnum,
               gpointer user_data)
{
	RemoveWalk *remove = user_data;
	g_autofree gchar *below = NULL;

	(void)info;

	switch (event) {
	case CLAWT_WALK_FOUND:
		/*
		 * Unlinked before it is asked what it is: whatever is not a
		 * directory is gone in one step, and only a directory has a
		 * next one.
		 */
		if (unlinkat(dir, name, 0) == 0 || errno == ENOENT) {
			remove->gone++;
			return CLAWT_WALK_NEXT;
		}
		remove->refused = errno;
		return CLAWT_WALK_ENTER;
	case CLAWT_WALK_LEFT:
		if (unlinkat(dir, name, AT_REMOVEDIR) == 0 || errno == ENOENT) {
			remove->gone++;
			return CLAWT_WALK_NEXT;
		}
		/* What was left further down is still in it. */
		if (remove->left > 0 && (errno == ENOTEMPTY || errno == EEXIST))
			return CLAWT_WALK_NEXT;
		errnum = errno;
		break;
	case CLAWT_WALK_FAILED:
		if (errnum == ENOENT)
			return CLAWT_WALK_NEXT;
		/* Not a directory: the unlink said why it is still there. */
		if (errnum == ENOTDIR || errnum == ELOOP)
			errnum = remove->refused;
		break;
	case CLAWT_WALK_DEEP:
		if (move_to_top(walk, remove, dir, name))
			return CLAWT_WALK_NEXT;
		/*
		 * Left where it is, and the rest goes on: a move needs room on
		 * the disk, and removing the rest is what makes some.
		 */
		errnum = errno;
		remove->left++;
		if (remove->why == NULL) {
			below = shown_below(walk, remove->shown, name);
			set_errno(&remove->why, errnum, "remove", below);
		}
		return CLAWT_WALK_NEXT;
	}

	/*
	 * What stands beside it goes all the same: a file nobody may remove
	 * kept a deleted agent's keys on disk for as long as it stood there.
	 */
	remove->left++;
	if (remove->why == NULL) {
		below = shown_below(walk, remove->shown, name);
		set_errno(&remove->why, errnum, "remove", below);
	}

	return CLAWT_WALK_NEXT;
}

gboolean
clawt_beneath_remove_at(gint dir, const gchar *name, const gchar *shown,
                        GError **error)
{
	RemoveWalk remove = { NULL, 0, 0, 0, 0, NULL, NULL };
	g_autoptr(GError) local = NULL;
	guint passes = 0;
	guint64 moves;
	guint64 gone;
	gint saved;

	g_return_val_if_fail(name != NULL, FALSE);
	g_return_val_if_fail(shown != NULL, FALSE);

	if (unlinkat(dir, name, 0) == 0 || errno == ENOENT)
		return TRUE;
	saved = errno;

	remove.shown = shown;
	remove.error = &local;

	/*
	 * Again as long as something was moved up, which is still there, or
	 * was left where it is by a pass that removed something else.
	 */
	do {
		gint child;

		do {
			child = openat(dir, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
			                          O_CLOEXEC);
		} while (child < 0 && errno == EINTR);

		if (child < 0 && passes > 0 && errno == ENOENT)
			return TRUE;
		if (child < 0) {
			set_errno(error, errno == ENOTDIR || errno == ELOOP ? saved
			                                                    : errno,
			          "remove", shown);
			return FALSE;
		}

		if (++passes > REMOVE_PASSES_MAX) {
			close(child);
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_BUSY,
			            "could not remove %s: directories are being added "
			            "to it", shown);
			return FALSE;
		}

		moves = remove.moves;
		gone = remove.gone;
		remove.left = 0;
		g_clear_error(&remove.why);
		if (!clawt_walk(child, on_remove_walk, &remove)) {
			if (local != NULL)
				g_propagate_error(error, g_steal_pointer(&local));
			else
				set_errno(error, errno, "read", shown);
			g_clear_error(&remove.why);
			return FALSE;
		}
	} while (remove.moves > moves ||
	         (remove.left > 0 && remove.gone > gone));

	if (remove.why != NULL) {
		g_propagate_error(error, g_steal_pointer(&remove.why));
		return FALSE;
	}

	if (unlinkat(dir, name, AT_REMOVEDIR) != 0 && errno != ENOENT) {
		set_errno(error, errno, "remove", shown);
		return FALSE;
	}

	return TRUE;
}
