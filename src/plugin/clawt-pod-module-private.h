/*
 * clawt-pod-module-private.h - What the automation asks of its module
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#pragma once

#include "core/clawt-event.h"
#include "plugin/clawt-pod-module.h"

G_BEGIN_DECLS

/*
 * Whether a pod can bind to @event at all: one of the documented kinds,
 * and not a rehearsal's.  Asked before an event is copied to the pods'
 * thread, since a busy fleet publishes mostly what no pod can hear.
 */
gboolean clawt_pod_module_hears(ClawtEvent *event);

/*
 * Has @self, and every instance made from it, give a pod its event from
 * inside the publish.  For a bus of the pods' own, where the publish is
 * already on their loop and nothing else is in the middle of a change;
 * queued a second time there, events would wait where no limit counts
 * them.
 */
void clawt_pod_module_set_immediate(ClawtPodModule *self);

G_END_DECLS
