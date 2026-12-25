/*
 * clawt-walk.c - A directory tree, no deeper than a fixed number of levels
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
 * every directory it is in open, so that nothing is looked up twice, and
 * stops going down at CLAWT_WALK_LEVELS.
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
	DIR   *listing;
	gint   fd;        /* @listing's */
	gchar *name;      /* in the level above */
	gsize  where;     /* the length of the path without it */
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

	closedir(level->listing);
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

gint
clawt_walk_get_top(
	ClawtWalk *walk
){
	return ((Level *)g_ptr_array_index(walk->levels, 0))->fd;
}

/* Goes down into @fd, which is taken over; %FALSE with errno. */
static gboolean
push_level(
	ClawtWalk   *walk,
	gint         fd,
	const gchar *name
){
	DIR *listing = fdopendir(fd);
	Level *level;

	if (listing == NULL) {
		gint saved = errno;

		close(fd);
		errno = saved;
		return FALSE;
	}

	level = g_new0(Level, 1);
	level->listing = listing;
	level->fd = fd;
	level->name = g_strdup(name);
	level->where = walk->where->len;

	if (name != NULL) {
		if (walk->where->len > 0)
			g_string_append_c(walk->where, '/');
		g_string_append(walk->where, name);
	}
	g_ptr_array_add(walk->levels, level);

	return TRUE;
}

/* Back to the level above; the name of the one that was left. */
static gchar *
pop_level(
	ClawtWalk *walk
){
	Level *level = top_of(walk);
	gchar *name = g_steal_pointer(&level->name);

	g_string_truncate(walk->where, level->where);
	g_ptr_array_set_size(walk->levels, (gint)walk->levels->len - 1);

	return name;
}

/* The next name of the level in hand, or %NULL; valid until the next. */
static const gchar *
next_name(
	Level *level
){
	struct dirent *entry;

	do {
		entry = readdir(level->listing);
	} while (entry != NULL && (strcmp(entry->d_name, ".") == 0 ||
	                           strcmp(entry->d_name, "..") == 0));

	return entry != NULL ? entry->d_name : NULL;
}

gboolean
clawt_walk(
	gint          fd,
	ClawtWalkFunc func,
	gpointer      user_data
){
	ClawtWalk walk;
	ClawtWalkAnswer answer = CLAWT_WALK_NEXT;
	gboolean going;
	gint saved;

	g_return_val_if_fail(func != NULL, FALSE);

	walk.levels = g_ptr_array_new_with_free_func(level_free);
	walk.where = g_string_new(NULL);
	going = push_level(&walk, fd, NULL);
	saved = errno;

	while (going) {
		Level *level = top_of(&walk);
		const gchar *name = answer == CLAWT_WALK_UP ? NULL
		                                            : next_name(level);
		struct stat info;
		gint child;

		if (name == NULL) {
			g_autofree gchar *left = pop_level(&walk);

			if (walk.levels->len == 0)
				break;
			answer = func(&walk, CLAWT_WALK_LEFT, top_of(&walk)->fd, left,
			              NULL, 0, user_data);
			going = answer != CLAWT_WALK_STOP;
			continue;
		}

		if (fstatat(level->fd, name, &info, AT_SYMLINK_NOFOLLOW) != 0) {
			answer = func(&walk, CLAWT_WALK_FAILED, level->fd, name, NULL,
			              errno, user_data);
			going = answer != CLAWT_WALK_STOP;
			continue;
		}

		answer = func(&walk, CLAWT_WALK_FOUND, level->fd, name, &info, 0,
		              user_data);
		going = answer != CLAWT_WALK_STOP;
		if (answer != CLAWT_WALK_ENTER)
			continue;

		if (clawt_walk_get_depth(&walk) >= CLAWT_WALK_LEVELS) {
			answer = func(&walk, CLAWT_WALK_DEEP, level->fd, name, &info, 0,
			              user_data);
			going = answer != CLAWT_WALK_STOP;
			continue;
		}

		do {
			child = openat(level->fd, name, O_RDONLY | O_DIRECTORY |
			                                O_NOFOLLOW | O_CLOEXEC);
		} while (child < 0 && errno == EINTR);

		if (child < 0 || !push_level(&walk, child, name)) {
			answer = func(&walk, CLAWT_WALK_FAILED, level->fd, name, &info,
			              errno, user_data);
			going = answer != CLAWT_WALK_STOP;
		}
	}

	g_ptr_array_unref(walk.levels);
	g_string_free(walk.where, TRUE);
	errno = saved;

	return going;
}
