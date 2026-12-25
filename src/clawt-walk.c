/*
 * clawt-walk.c - A directory tree of any depth, in bounded descriptors
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A function that called itself for each directory held a stack frame and
 * a descriptor per level, and what an agent's container leaves in a
 * directory the daemon walks can be thousands of levels deep: the
 * daemon's worker ran out of stack.  This keeps its place in memory, holds
 * the first levels open, and climbs back out of the deeper ones by "..",
 * which it believes only when that is the directory it came from.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "clawt-walk.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

typedef struct {
	DIR     *listing;   /* open, for a kept level */
	GString *names;     /* what is left of a deeper one, NUL after each */
	gsize    at;        /* the next in @names */
	gint     fd;        /* -1 while a deeper one is being walked below */
	dev_t    device;
	ino_t    inode;
	gchar   *name;      /* in the level above */
	gsize    where;     /* the length of the path without it */
} Level;

struct _ClawtWalk {
	GPtrArray *levels;
	GString   *where;
};

static void
level_free(
	gpointer data
){
	Level *level = data;

	if (level->listing != NULL)
		closedir(level->listing);
	else if (level->fd >= 0)
		close(level->fd);
	if (level->names != NULL)
		g_string_free(level->names, TRUE);
	g_free(level->name);
	g_free(level);
}

static Level *
top_of(
	ClawtWalk *walk
){
	return g_ptr_array_index(walk->levels, walk->levels->len - 1);
}

guint
clawt_walk_get_depth(
	ClawtWalk *walk
){
	return walk->levels->len - 1;
}

const gchar *
clawt_walk_get_where(
	ClawtWalk *walk
){
	return walk->where->str;
}

/* Every name in the directory at once, so that it can be closed. */
static GString *
read_names(
	gint fd
){
	gint again = openat(fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	DIR *listing = again >= 0 ? fdopendir(again) : NULL;
	struct dirent *entry;
	GString *names;

	if (listing == NULL) {
		gint saved = errno;

		if (again >= 0)
			close(again);
		errno = saved;
		return NULL;
	}

	names = g_string_new(NULL);
	while ((entry = readdir(listing)) != NULL)
		g_string_append_len(names, entry->d_name,
		                    (gssize)strlen(entry->d_name) + 1);
	closedir(listing);

	return names;
}

/* Goes down into @fd, which is taken over; %FALSE with errno. */
static gboolean
push_level(
	ClawtWalk   *walk,
	gint         fd,
	const gchar *name
){
	Level *level = g_new0(Level, 1);
	struct stat info;
	gint saved;

	level->fd = fd;
	level->name = g_strdup(name);
	level->where = walk->where->len;

	if (fstat(fd, &info) != 0)
		goto failed;
	level->device = info.st_dev;
	level->inode = info.st_ino;

	if (walk->levels->len <= CLAWT_WALK_KEPT_LEVELS)
		level->listing = fdopendir(fd);
	else
		level->names = read_names(fd);
	if (level->listing == NULL && level->names == NULL)
		goto failed;

	/* The one above is opened again on the way back. */
	if (walk->levels->len > 0 && top_of(walk)->listing == NULL) {
		close(top_of(walk)->fd);
		top_of(walk)->fd = -1;
	}

	if (name != NULL && walk->levels->len <= CLAWT_WALK_KEPT_LEVELS) {
		if (walk->where->len > 0)
			g_string_append_c(walk->where, '/');
		g_string_append(walk->where, name);
	}
	g_ptr_array_add(walk->levels, level);

	return TRUE;

failed:
	saved = errno;
	level_free(level);
	errno = saved;
	return FALSE;
}

/*
 * Back to the level above, or, when the directory was moved meanwhile, to
 * the nearest one that is still open, with @out_lost set.  The first
 * levels always are.
 */
static gchar *
pop_level(
	ClawtWalk *walk,
	gboolean  *out_lost
){
	Level *level = top_of(walk);
	gchar *name = g_steal_pointer(&level->name);
	Level *above;

	*out_lost = FALSE;
	g_string_truncate(walk->where, level->where);

	if (walk->levels->len == 1) {
		g_ptr_array_set_size(walk->levels, 0);
		return name;
	}

	above = g_ptr_array_index(walk->levels, walk->levels->len - 2);
	if (above->fd < 0) {
		struct stat info;
		gint fd = openat(level->fd, "..", O_RDONLY | O_DIRECTORY |
		                                  O_NOFOLLOW | O_CLOEXEC);

		if (fd >= 0 && fstat(fd, &info) == 0 &&
		    info.st_dev == above->device && info.st_ino == above->inode) {
			above->fd = fd;
		} else {
			if (fd >= 0)
				close(fd);
			*out_lost = TRUE;
		}
	}

	do {
		g_ptr_array_set_size(walk->levels, (gint)walk->levels->len - 1);
	} while (top_of(walk)->fd < 0);

	return name;
}

/* The next name of the level in hand, or %NULL; valid until the next. */
static const gchar *
next_name(
	Level *level
){
	const gchar *name;

	do {
		if (level->listing != NULL) {
			struct dirent *entry = readdir(level->listing);

			if (entry == NULL)
				return NULL;
			name = entry->d_name;
		} else {
			if (level->at >= level->names->len)
				return NULL;
			name = level->names->str + level->at;
			level->at += strlen(name) + 1;
		}
	} while (strcmp(name, ".") == 0 || strcmp(name, "..") == 0);

	return name;
}

gboolean
clawt_walk(
	gint          fd,
	ClawtWalkFunc func,
	gpointer      user_data
){
	ClawtWalk walk;
	gboolean going;
	gint saved;

	g_return_val_if_fail(func != NULL, FALSE);

	walk.levels = g_ptr_array_new_with_free_func(level_free);
	walk.where = g_string_new(NULL);
	going = push_level(&walk, fd, NULL);
	saved = errno;

	while (going && walk.levels->len > 0) {
		Level *level = top_of(&walk);
		const gchar *name = next_name(level);
		ClawtWalkAnswer answer;
		struct stat info;
		gint child;

		if (name == NULL) {
			gboolean lost;
			g_autofree gchar *left = pop_level(&walk, &lost);

			if (walk.levels->len == 0)
				break;
			level = top_of(&walk);
			answer = lost
				? func(&walk, CLAWT_WALK_LOST, level->fd, NULL, NULL, 0,
				       user_data)
				: func(&walk, CLAWT_WALK_LEFT, level->fd, left, NULL, 0,
				       user_data);
			going = answer != CLAWT_WALK_STOP;
			continue;
		}

		if (fstatat(level->fd, name, &info, AT_SYMLINK_NOFOLLOW) != 0) {
			going = func(&walk, CLAWT_WALK_FAILED, level->fd, name, NULL,
			             errno, user_data) != CLAWT_WALK_STOP;
			continue;
		}

		answer = func(&walk, CLAWT_WALK_FOUND, level->fd, name, &info, 0,
		              user_data);
		going = answer != CLAWT_WALK_STOP;
		if (answer != CLAWT_WALK_ENTER)
			continue;

		do {
			child = openat(level->fd, name, O_RDONLY | O_DIRECTORY |
			                                O_NOFOLLOW | O_CLOEXEC);
		} while (child < 0 && errno == EINTR);

		if (child < 0 || !push_level(&walk, child, name))
			going = func(&walk, CLAWT_WALK_FAILED, level->fd, name, &info,
			             errno, user_data) != CLAWT_WALK_STOP;
	}

	g_ptr_array_unref(walk.levels);
	g_string_free(walk.where, TRUE);
	errno = saved;

	return going;
}
