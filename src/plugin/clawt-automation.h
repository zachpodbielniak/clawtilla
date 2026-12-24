/*
 * clawt-automation.h - Running the pods that watch a fleet
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A podomation engine, embedded in the daemon, with clawtilla itself
 * registered into it as a module.  That is what makes a pod able to say
 * "when the researcher breaks, restart it and tell me" in one file with
 * nothing else running.
 *
 * The module is registered rather than shipped upstream: podomation has
 * no business knowing what an agent is, and clawtilla has no business
 * waiting for somebody else's release to add a hook point.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>

#include "clawt-types.h"
#include "core/clawt-event-bus.h"
#include "plugin/clawt-pod-module.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_AUTOMATION (clawt_automation_get_type())

G_DECLARE_FINAL_TYPE(ClawtAutomation, clawt_automation, CLAWT, AUTOMATION,
                     GObject)

/**
 * clawt_automation_new:
 * @bus: the daemon's event bus
 * @context: (nullable): the main context the daemon runs on, or %NULL
 *   for the thread-default
 * @action: (scope notified): how to carry out an action
 * @user_data: data for @action
 *
 * The pods themselves run on a thread and a context of their own, so a
 * module that waits keeps nobody but the pods waiting.  @context is where
 * @action is called, because that is where the agents, tasks and rooms it
 * changes are used: an embedded daemon has to name the one it iterates,
 * or a pod's first action is never answered.
 *
 * Returns: (transfer full): a new #ClawtAutomation
 */
ClawtAutomation *clawt_automation_new(ClawtEventBus      *bus,
                                      GMainContext       *context,
                                      ClawtPodActionFunc  action,
                                      gpointer            user_data);

/**
 * clawt_automation_set_module_dir:
 * @self: a #ClawtAutomation
 * @module_dir: (nullable): the directory podomation's modules are in, or
 *   %NULL to look where a build and an install put them
 *
 * Where the modules a pod names are loaded from.  Before
 * clawt_automation_load().
 */
void clawt_automation_set_module_dir(ClawtAutomation *self,
                                     const gchar     *module_dir);

/**
 * clawt_automation_load:
 * @self: a #ClawtAutomation
 * @directory: where the pods live
 * @error: (out) (optional): return location for a #GError
 *
 * Reads every `*.pod` in @directory, by name, loads the podomation
 * modules they use, and starts what it finds.  Waits a few seconds for
 * the pods to be up and then returns, leaving them to it.
 *
 * A pod file is code the daemon runs as its user, so one that another
 * user owns or everybody may write to is a problem and is not read, and a
 * @directory like that is an error.
 *
 * A file that does not parse, or that uses a module there is none of,
 * disables *that file* with a warning naming
 * it, and the rest are loaded: one pod with a typo in it should not stop
 * the others, and a fleet whose automation silently all went away is
 * worse than one that lost a line of it loudly.
 *
 * **Once per object.** The engine underneath will not start twice, and
 * a second call is refused with %CLAWT_ERROR_NOT_SUPPORTED rather than
 * with podomation's own message about an engine state; reloading means
 * dropping this #ClawtAutomation and building another, which is what
 * the daemon does across a restart. A refused second call leaves
 * clawt_automation_get_problems() reporting the first load.
 *
 * A missing @directory, or a %NULL one, is not a failure: most fleets
 * have no automation, and creating the directory to hold nothing would
 * be a file appearing in somebody's home for a feature they never used.
 *
 * Returns: %TRUE if the engine started, whatever individual files did
 */
gboolean clawt_automation_load(ClawtAutomation  *self,
                               const gchar      *directory,
                               GError          **error);

/**
 * clawt_automation_stop:
 * @self: a #ClawtAutomation
 *
 * Stops every pod, once each has been given `on_daemon_stopped`.  An
 * action it asks of clawtilla then is refused; another module's runs.
 * A handler that does not return within a few seconds is left behind.
 */
void clawt_automation_stop(ClawtAutomation *self);

/**
 * clawt_automation_list_pods:
 * @self: a #ClawtAutomation
 *
 * Returns: (transfer full) (array zero-terminated=1): the pods that
 *   loaded
 */
GStrv clawt_automation_list_pods(ClawtAutomation *self);

/**
 * clawt_automation_get_problems:
 * @self: a #ClawtAutomation
 *
 * What did not load, and why: one string per `*.pod` file, naming the
 * file and the parser's message.  Replaced wholesale by each
 * clawt_automation_load(), so it describes the last load and not the
 * history of them.
 *
 * **No client can reach this, and none does.** It said it was kept "so
 * a client can show that a pod file is broken", and that was not true
 * in a way no caller could fix: the daemon is the only owner of a
 * #ClawtAutomation, and a client reaches the daemon over IPC -- so a
 * client showing a broken pod file needs an IPC verb reporting what
 * this returns, and there is none. Until there is, the daemon's log is
 * the whole report, which ~docs/automation.org~ says in as many words
 * under "What a broken pod costs".
 *
 * The accessor is kept rather than deleted because the state behind it
 * is real and this is the door to it: whoever adds that verb needs
 * exactly this, and clawt_automation_list_pods() beside it, which has
 * no caller for the same reason.
 *
 * Returns: (transfer none) (element-type utf8): the problems
 */
GPtrArray *clawt_automation_get_problems(ClawtAutomation *self);

G_END_DECLS
