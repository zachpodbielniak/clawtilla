/*
 * clawt-walk.h - A directory tree, no deeper than a fixed number of levels
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Private to the library: not in <clawtilla.h>.
 */

#pragma once

#include <glib.h>
#include <sys/stat.h>

G_BEGIN_DECLS

/*
 * How far down a walk goes, with a descriptor for each level.  What is in
 * a directory that deep is never read: whoever walks is told of it once
 * (CLAWT_WALK_DEEP) and decides about it as a whole.  Going on would mean
 * climbing back by "..", which costs the kernel the whole depth each time:
 * 60000 levels were 37 seconds of one sweep.
 */
#define CLAWT_WALK_LEVELS (64)

typedef struct _ClawtWalk ClawtWalk;

typedef enum {
	CLAWT_WALK_FOUND,   /* an entry; the answer decides what is next */
	CLAWT_WALK_LEFT,    /* a directory that was entered is done */
	CLAWT_WALK_FAILED,  /* it could not be asked about or entered: @errnum */
	CLAWT_WALK_DEEP     /* a directory to enter, but as deep as a walk goes:
	                     * what is in it is not read */
} ClawtWalkEvent;

typedef enum {
	CLAWT_WALK_NEXT,    /* do not enter it */
	CLAWT_WALK_ENTER,   /* a directory: what is in it next */
	CLAWT_WALK_UP,      /* no more of the directory in hand */
	CLAWT_WALK_STOP     /* no more of the walk */
} ClawtWalkAnswer;

/*
 * @dir is the directory @name is in, open.  Only the answer to FOUND says
 * whether to enter; to the others, anything but UP and STOP goes on.
 */
typedef ClawtWalkAnswer (*ClawtWalkFunc)(
	ClawtWalk         *walk,
	ClawtWalkEvent     event,
	gint               dir,
	const gchar       *name,
	const struct stat *info,
	gint               errnum,
	gpointer           user_data
);

/*
 * Everything under @fd, which is taken over.  No link is followed, and
 * nothing is looked up from the top again.  %FALSE when it was stopped or
 * @fd could not be read (errno says why).
 */
gboolean clawt_walk(
	gint          fd,
	ClawtWalkFunc func,
	gpointer      user_data
);

/* How many directories below the top the one in hand is: 0 is the top. */
guint clawt_walk_get_depth(ClawtWalk *walk);

/* The directory in hand, from the top, "" for the top itself. */
const gchar *clawt_walk_get_where(ClawtWalk *walk);

/* The descriptor of the top. */
gint clawt_walk_get_top(ClawtWalk *walk);

G_END_DECLS
