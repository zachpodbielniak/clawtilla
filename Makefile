# Makefile - Main build file for clawtilla
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage:
#   make                 - Release build to build/release/
#   make DEBUG=1         - Debug build to build/debug/
#   make test            - Run the hermetic test suite
#   make install         - Install to PREFIX
#   make help            - Show all targets
#
# Deliberately mirrors deps/libreclaw/Makefile: same phase serialization,
# same goal-mixing guard, same generated-header handling.

# When clean and build targets appear together (e.g. make clean all -j),
# serialize them via sub-make so clean finishes before the build starts.
#
# Two or more *build* goals are serialized the same way, one sub-make per
# goal, in the order given (VENTURE #410).  `make -j all test` used to run
# both in one make: `all`'s recipe builds deps/libreclaw in a sub-make
# while `test`'s prerequisites reach $(LIBRECLAW_STATIC), whose recipe --
# on a fresh checkout, where the archive is not there yet -- builds
# deps/libreclaw in a second sub-make at the same time.  Two copies of
# libreclaw's module step then wrote the same `.so.tmp` files and the
# build failed with `mv: cannot stat ...so.tmp` and no compiler message.
# The documented gate, `make DEBUG=1 ASAN=1 clean all test`, is exactly
# that shape after its clean.  Each goal is still built with the full -j
# inside its own sub-make; only the goals themselves wait for each other.
CLAWT_CLEAN_GOALS := $(filter clean clean-all clean-deps distclean,$(MAKECMDGOALS))
CLAWT_BUILD_GOALS := $(filter-out clean clean-all clean-deps distclean,$(MAKECMDGOALS))

ifneq ($(or $(and $(CLAWT_CLEAN_GOALS),$(CLAWT_BUILD_GOALS)),$(word 2,$(CLAWT_BUILD_GOALS))),)

.PHONY: $(MAKECMDGOALS) __serialize
#
# `@:` rather than the usual `;` empty recipe.  With `;` make prints
# "Nothing to be done for 'all'." after every mixed build -- for the
# second and later goals sharing this rule, once __serialize is up to
# date.  The build did happen and the exit status is 0, but that
# sentence is the exact one that used to mean `make tests` had compiled
# nothing, so the documented commands ended by saying what a broken
# target says.  A no-op recipe is work as far as make is concerned.
#
$(MAKECMDGOALS): __serialize
	@:
__serialize:
ifneq ($(CLAWT_CLEAN_GOALS),)
	$(MAKE) --no-print-directory $(CLAWT_CLEAN_GOALS)
endif
	@set -e; for goal in $(CLAWT_BUILD_GOALS); do \
		$(MAKE) --no-print-directory "$$goal"; \
	done

__MIXED := 1
endif

# The distribution's packages, not the vendored ones: Fedora, Debian/Ubuntu
# or Arch, detected from /etc/os-release.  An ostree-booted host is refused
# with the package list printed, because its packages belong in the image.
# INSTALL_DEPS_FLAGS passes options through (--build-only, --yes, --print).
#
# It is the first thing run on a machine with none of the packages, and
# parsing the rest of this file probes pkg-config fifteen times -- so asked
# for on its own, everything below is skipped and the target that fixes
# the problem does not open with a page of "Package glib-2.0 was not
# found".  It must be *all* of it: skipping only config.mk left OUTDIR
# empty and a $(shell find $(OUTDIR) ...) further down walked /.
INSTALL_DEPS_FLAGS ?=
.PHONY: install-deps  ## Install build and runtime packages for Fedora, Debian/Ubuntu or Arch
install-deps:
	@bash tools/clawt-install-deps.sh $(INSTALL_DEPS_FLAGS)

ifneq ($(strip $(MAKECMDGOALS)),install-deps)
ifndef __MIXED

# Capture git commit SHA for version info; append -UNSTAGED if the tree is dirty
GIT_SHA_BASE := $(shell git rev-parse --short=12 HEAD 2>/dev/null || echo "unknown")
GIT_DIRTY    := $(shell git diff --quiet && git diff --cached --quiet || echo "-UNSTAGED")
GIT_SHA      := $(GIT_SHA_BASE)$(GIT_DIRTY)

include config.mk

# rules.mk is included further down and its first rule would otherwise
# become the default goal, so a bare `make` would build a directory stamp
# and nothing else.  Pin the default explicitly.
.DEFAULT_GOAL := all

# ============================================================
# Public headers (installed to $(INCLUDEDIR)/clawtilla-1.0/)
# ============================================================
PUBLIC_HEADERS = \
	$(SRCDIR)/clawtilla.h \
	$(SRCDIR)/clawt-types.h \
	$(SRCDIR)/clawt-enums.h \
	$(SRCDIR)/clawt-error.h \
	$(SRCDIR)/clawt-util.h \
	$(SRCDIR)/clawt-disk.h \
	$(SRCDIR)/clawt-beneath.h \
	$(SRCDIR)/clawt-backup.h \
	$(SRCDIR)/clawt-qr.h \
	$(SRCDIR)/config/clawt-config-schema.h \
	$(SRCDIR)/config/clawt-choices.h \
	$(SRCDIR)/config/clawt-appearance.h \
	$(SRCDIR)/config/clawt-secret-ref.h \
	$(SRCDIR)/config/clawt-secret-cache.h \
	$(SRCDIR)/core/clawt-event.h \
	$(SRCDIR)/core/clawt-notice-store.h \
	$(SRCDIR)/core/clawt-daemon.h \
	$(SRCDIR)/core/clawt-update.h \
	$(SRCDIR)/agent/clawt-hold.h \
	$(SRCDIR)/integration/clawt-integration-field.h \
	$(SRCDIR)/core/clawt-event-bus.h \
	$(SRCDIR)/core/clawt-event-log.h \
	$(SRCDIR)/core/clawt-sentinel.h \
	$(SRCDIR)/integration/clawt-connector.h \
	$(SRCDIR)/integration/clawt-connector-relay.h \
	$(SRCDIR)/integration/clawt-connector-registry.h \
	$(SRCDIR)/integration/clawt-integration.h \
	$(SRCDIR)/integration/clawt-venture.h \
	$(SRCDIR)/integration/clawt-venture-bridge.h \
	$(SRCDIR)/integration/clawt-venture-mirror.h \
	$(SRCDIR)/integration/clawt-grok.h \
	$(SRCDIR)/integration/clawt-grok-store.h \
	$(SRCDIR)/integration/clawt-oauth.h \
	$(SRCDIR)/integration/clawt-mcp-auth.h \
	$(SRCDIR)/integration/clawt-mcp-http-client.h \
	$(SRCDIR)/integration/clawt-higgsfield-mcp.h \
	$(SRCDIR)/integration/clawt-connector-accounts.h \
	$(SRCDIR)/integration/clawt-broker.h \
	$(SRCDIR)/integration/clawt-matrix.h \
	$(SRCDIR)/integration/clawt-matrix-rtc.h \
	$(SRCDIR)/integration/clawt-notify.h \
	$(SRCDIR)/config/clawt-config.h \
	$(SRCDIR)/config/clawt-config-render.h \
	$(SRCDIR)/config/clawt-model-fallback.h \
	$(SRCDIR)/computer/clawt-mount.h \
	$(SRCDIR)/computer/clawt-exchange.h \
	$(SRCDIR)/computer/clawt-observable.h \
	$(SRCDIR)/computer/clawt-screen.h \
	$(SRCDIR)/computer/clawt-saved-steps.h \
	$(SRCDIR)/computer/clawt-takeover.h \
	$(SRCDIR)/computer/clawt-observer.h \
	$(SRCDIR)/computer/clawt-image-catalog.h \
	$(SRCDIR)/link/clawt-link.h \
	$(SRCDIR)/link/clawt-link-server.h \
	$(SRCDIR)/ipc/clawt-ipc-proto.h \
	$(SRCDIR)/ipc/clawt-tailscale.h \
	$(SRCDIR)/ipc/clawt-tailscale-serve.h \
	$(SRCDIR)/ipc/clawt-ipc-server.h \
	$(SRCDIR)/ipc/clawt-client.h \
	$(SRCDIR)/ipc/clawt-client-attachment.h \
	$(SRCDIR)/ipc/clawt-connection.h \
	$(SRCDIR)/ipc/clawt-device-store.h \
	$(SRCDIR)/ipc/clawt-pair-uri.h \
	$(SRCDIR)/mailbox/clawt-mailbox-item.h \
	$(SRCDIR)/memory/clawt-memory.h \
	$(SRCDIR)/memory/clawt-memory-store.h \
	$(SRCDIR)/memory/clawt-memory-journal.h \
	$(SRCDIR)/memory/clawt-memory-scopes.h \
	$(SRCDIR)/memory/clawt-transcript-index.h \
	$(SRCDIR)/memory/clawt-summariser.h \
	$(SRCDIR)/memory/clawt-operator-profile.h \
	$(SRCDIR)/memory/clawt-memory-review.h \
	$(SRCDIR)/usage/clawt-usage-ledger.h \
	$(SRCDIR)/usage/clawt-usage-chart.h \
	$(SRCDIR)/usage/clawt-task-sources.h \
	$(SRCDIR)/usage/clawt-usage.h \
	$(SRCDIR)/usage/clawt-provider-usage.h \
	$(SRCDIR)/browser/clawt-browser.h \
	$(SRCDIR)/browser/clawt-secret-vault.h \
	$(SRCDIR)/browser/clawt-totp.h \
	$(SRCDIR)/mailbox/clawt-mailbox.h \
	$(SRCDIR)/mailbox/clawt-mailbox-router.h \
	$(SRCDIR)/mailbox/clawt-session-brief.h \
	$(SRCDIR)/mailbox/clawt-ack-check.h \
	$(SRCDIR)/agent/clawt-agent-runtime.h \
	$(SRCDIR)/agent/clawt-process-runtime.h \
	$(SRCDIR)/agent/clawt-embedded-runtime.h \
	$(SRCDIR)/agent/clawt-agent.h \
	$(SRCDIR)/agent/clawt-agent-manager.h \
	$(SRCDIR)/agent/clawt-session-clear.h \
	$(SRCDIR)/agent/clawt-matrix-state.h \
	$(SRCDIR)/agent/clawt-session-dir.h \
	$(SRCDIR)/agent/clawt-workspace.h \
	$(SRCDIR)/agent/clawt-file-plan.h \
	$(SRCDIR)/agent/clawt-avatar.h \
	$(SRCDIR)/agent/clawt-face.h \
	$(SRCDIR)/agent/clawt-team.h \
	$(SRCDIR)/agent/clawt-ephemeral-name.h \
	$(SRCDIR)/office/clawt-office-presence.h \
	$(SRCDIR)/office/clawt-office-world.h \
	$(SRCDIR)/office/clawt-office-director.h \
	$(SRCDIR)/office/clawt-office-pack.h \
	$(SRCDIR)/office/clawt-office-frames.h \
	$(SRCDIR)/office/clawt-office-view.h \
	$(SRCDIR)/office/clawt-office-camera.h \
	$(SRCDIR)/office/clawt-office-board.h \
	$(SRCDIR)/agent/clawt-agent-confine.h \
	$(SRCDIR)/agent/clawt-agent-launch.h \
	$(SRCDIR)/agent/clawt-agent-login.h \
	$(SRCDIR)/agent/clawt-agent-store.h \
	$(SRCDIR)/computer/clawt-exec-result.h \
	$(SRCDIR)/computer/clawt-computer-files.h \
	$(SRCDIR)/computer/clawt-sandbox.h \
	$(SRCDIR)/net/clawt-net-policy.h \
	$(SRCDIR)/federation/clawt-fleet-key.h \
	$(SRCDIR)/federation/clawt-fed-envelope.h \
	$(SRCDIR)/federation/clawt-fed-seal.h \
	$(SRCDIR)/federation/clawt-fed-grant.h \
	$(SRCDIR)/federation/clawt-fed-selector.h \
	$(SRCDIR)/federation/clawt-fed-invite.h \
	$(SRCDIR)/federation/clawt-fed-registry.h \
	$(SRCDIR)/federation/clawt-fed-transport.h \
	$(SRCDIR)/federation/clawt-fed-server.h \
	$(SRCDIR)/federation/clawt-fed-link.h \
	$(SRCDIR)/federation/clawt-fed-view.h \
	$(SRCDIR)/federation/clawt-fed-store.h \
	$(SRCDIR)/net/clawt-egress-gate.h \
	$(SRCDIR)/net/clawt-egress-broker.h \
	$(SRCDIR)/computer/clawt-computer.h \
	$(SRCDIR)/computer/clawt-null-computer.h \
	$(SRCDIR)/computer/clawt-host-computer.h \
	$(SRCDIR)/computer/clawt-display-server.h \
	$(SRCDIR)/computer/clawt-display-computer.h \
	$(SRCDIR)/computer/clawt-vnc-auth.h \
	$(SRCDIR)/computer/clawt-pod-bridge.h \
	$(SRCDIR)/computer/clawt-container-computer.h \
	$(SRCDIR)/computer/clawt-distrobox-computer.h \
	$(SRCDIR)/computer/clawt-container-limits.h \
	$(SRCDIR)/computer/clawt-container-seccomp.h \
	$(SRCDIR)/computer/clawt-container-usage.h \
	$(SRCDIR)/computer/clawt-selinux-level.h \
	$(SRCDIR)/computer/clawt-wake.h \
	$(SRCDIR)/computer/clawt-cloud-init.h \
	$(SRCDIR)/computer/clawt-vm-image.h \
	$(SRCDIR)/computer/clawt-vm-computer.h \
	$(SRCDIR)/computer/clawt-desktop.h \
	$(SRCDIR)/computer/clawt-guest-desktop.h \
	$(SRCDIR)/computer/clawt-desktop-relay.h \
	$(SRCDIR)/computer/clawt-computer-factory.h \
	$(SRCDIR)/chat/clawt-message.h \
	$(SRCDIR)/chat/clawt-reaction.h \
	$(SRCDIR)/chat/clawt-emoji.h \
	$(SRCDIR)/chat/clawt-mention.h \
	$(SRCDIR)/chat/clawt-turn-step.h \
	$(SRCDIR)/chat/clawt-activity.h \
	$(SRCDIR)/chat/clawt-chat-run.h \
	$(SRCDIR)/chat/clawt-chat-layout.h \
	$(SRCDIR)/chat/clawt-chat-fold.h \
	$(SRCDIR)/chat/clawt-open-target.h \
	$(SRCDIR)/decision/clawt-decision.h \
	$(SRCDIR)/decision/clawt-decision-store.h \
	$(SRCDIR)/decision/clawt-decision-view.h \
	$(SRCDIR)/decision/clawt-verify-prompt.h \
	$(SRCDIR)/chat/clawt-attachment.h \
	$(SRCDIR)/chat/clawt-preamble.h \
	$(SRCDIR)/chat/clawt-merge.h \
	$(SRCDIR)/chat/clawt-round.h \
	$(SRCDIR)/chat/clawt-markdown.h \
	$(SRCDIR)/chat/clawt-export.h \
	$(SRCDIR)/chat/clawt-history-pages.h \
	$(SRCDIR)/chat/clawt-loop-guard.h \
	$(SRCDIR)/chat/clawt-repeat-watch.h \
	$(SRCDIR)/chat/clawt-turn-watch.h \
	$(SRCDIR)/chat/clawt-busy-watch.h \
	$(SRCDIR)/chat/clawt-rescue.h \
	$(SRCDIR)/chat/clawt-steer-queue.h \
	$(SRCDIR)/chat/clawt-steer-policy.h \
	$(SRCDIR)/chat/clawt-crosstalk.h \
	$(SRCDIR)/chat/clawt-change.h \
	$(SRCDIR)/integration/clawt-media.h \
	$(SRCDIR)/inbox/clawt-inbox.h \
	$(SRCDIR)/point/clawt-point.h \
	$(SRCDIR)/point/clawt-point-settings.h \
	$(SRCDIR)/point/clawt-point-capture.h \
	$(SRCDIR)/point/clawt-point-shortcut.h \
	$(SRCDIR)/point/clawt-point-session.h \
	$(SRCDIR)/point/clawt-point-markup.h \
	$(SRCDIR)/view/clawt-view-tools.h \
	$(SRCDIR)/view/clawt-view-lease.h \
	$(SRCDIR)/view/clawt-view-desk.h \
	$(SRCDIR)/view/clawt-view-relay.h \
	$(SRCDIR)/view/clawt-view-host.h \
	$(SRCDIR)/call/clawt-call-media.h \
	$(SRCDIR)/call/clawt-call-line.h \
	$(SRCDIR)/call/clawt-call-transport.h \
	$(SRCDIR)/call/clawt-call-realtime.h \
	$(SRCDIR)/call/clawt-call-responder.h \
	$(SRCDIR)/call/clawt-call-portrait.h \
	$(SRCDIR)/call/clawt-call-speech.h \
	$(SRCDIR)/call/clawt-call-engine.h \
	$(SRCDIR)/call/clawt-call-pipe.h \
	$(SRCDIR)/call/clawt-call-phone.h \
	$(SRCDIR)/call/clawt-call-source.h \
	$(SRCDIR)/call/clawt-call-models.h \
	$(SRCDIR)/call/clawt-call.h \
	$(SRCDIR)/call/clawt-call-check.h \
	$(SRCDIR)/call/clawt-call-helper.h \
	$(SRCDIR)/inbox/clawt-inbox-store.h \
	$(SRCDIR)/inbox/clawt-inbox-backend.h \
	$(SRCDIR)/inbox/clawt-inbox-agentmail.h \
	$(SRCDIR)/inbox/clawt-inbox-jmap.h \
	$(SRCDIR)/inbox/clawt-inbox-service.h \
	$(SRCDIR)/inbox/clawt-mailserver.h \
	$(SRCDIR)/office/clawt-office-sheet.h \
	$(SRCDIR)/office/clawt-office-face.h \
	$(SRCDIR)/office/clawt-office-restyle.h \
	$(SRCDIR)/office/clawt-office-body.h \
	$(SRCDIR)/chat/clawt-draft-store.h \
	$(SRCDIR)/chat/clawt-room.h \
	$(SRCDIR)/chat/clawt-room-manager.h \
	$(SRCDIR)/chat/clawt-read-store.h \
	$(SRCDIR)/chat/clawt-session-store.h \
	$(SRCDIR)/task/clawt-cron.h \
	$(SRCDIR)/task/clawt-task.h \
	$(SRCDIR)/task/clawt-task-manager.h \
	$(SRCDIR)/task/clawt-task-scope.h \
	$(SRCDIR)/task/clawt-board.h \
	$(SRCDIR)/task/clawt-roster.h \
	$(SRCDIR)/task/clawt-provenance.h \
	$(SRCDIR)/task/clawt-rehearsal.h \
	$(SRCDIR)/task/clawt-stuck-watch.h \
	$(SRCDIR)/task/clawt-handoff.h \
	$(SRCDIR)/task/clawt-handoff-store.h \
	$(SRCDIR)/task/clawt-task-store.h \
	$(SRCDIR)/task/clawt-routine-runner.h \
	$(SRCDIR)/task/clawt-routine-calendar.h \
	$(SRCDIR)/task/clawt-incident.h \
	$(SRCDIR)/wait/clawt-condition.h \
	$(SRCDIR)/trigger/clawt-trigger-event.h \
	$(SRCDIR)/trigger/clawt-trigger-provider.h \
	$(SRCDIR)/trigger/clawt-trigger.h \
	$(SRCDIR)/trigger/clawt-trigger-store.h \
	$(SRCDIR)/trigger/clawt-webhook-ingress.h \
	$(SRCDIR)/plugin/clawt-param-info.h \
	$(SRCDIR)/plugin/clawt-plugin.h \
	$(SRCDIR)/plugin/clawt-plugin-manager.h \
	$(SRCDIR)/plugin/clawt-pod-module.h \
	$(SRCDIR)/plugin/clawt-automation.h \
	$(SRCDIR)/interfaces/clawt-event-handler.h \
	$(SRCDIR)/interfaces/clawt-tool-provider.h \
	$(SRCDIR)/interfaces/clawt-computer-provider.h \
	$(SRCDIR)/interfaces/clawt-integration-provider.h \
	$(SRCDIR)/mcp/clawt-mcp-directory.h \
	$(SRCDIR)/mcp/clawt-mcp-relay.h \
	$(SRCDIR)/mcp/clawt-mcp-result.h \
	$(SRCDIR)/mcp/clawt-mcp-app.h \
	$(SRCDIR)/mcp/clawt-mcp-app-call.h \
	$(SRCDIR)/mcp/clawt-mcp-socket.h \
	$(SRCDIR)/mcp/clawt-mcp-tools.h \
	$(SRCDIR)/skill/clawt-skill.h \
	$(SRCDIR)/skill/clawt-skill-scan.h \
	$(SRCDIR)/skill/clawt-skill-library.h \
	$(SRCDIR)/skill/clawt-skill-binding.h \
	$(SRCDIR)/skill/clawt-skill-provision.h \
	$(SRCDIR)/skill/clawt-skill-bundled.h \
	$(SRCDIR)/policy/clawt-policy.h \
	$(SRCDIR)/skill/clawt-skill-commands.h \
	$(SRCDIR)/skill/clawt-skill-proposal.h \
	$(SRCDIR)/ai/clawt-model-catalog.h \
	$(SRCDIR)/ai/clawt-agent-designer.h \
	$(SRCDIR)/teach/clawt-teach-trace.h \
	$(SRCDIR)/teach/clawt-teach-recorder.h \
	$(SRCDIR)/teach/clawt-agent-trace-recorder.h \
	$(SRCDIR)/teach/clawt-gowl-demo-recorder.h \
	$(SRCDIR)/teach/clawt-guest-demo-recorder.h \
	$(SRCDIR)/teach/clawt-skill-synthesizer.h

# ============================================================
# Library sources
# ============================================================
LIB_SOURCES = \
	$(SRCDIR)/clawt-enums.c \
	$(SRCDIR)/clawt-error.c \
	$(SRCDIR)/clawt-util.c \
	$(SRCDIR)/clawt-disk.c \
	$(SRCDIR)/clawt-beneath.c \
	$(SRCDIR)/clawt-walk.c \
	$(SRCDIR)/clawt-git-remote.c \
	$(SRCDIR)/clawt-http.c \
	$(SRCDIR)/clawt-net.c \
	$(SRCDIR)/clawt-store-writer.c \
	$(SRCDIR)/clawt-descriptors.c \
	$(SRCDIR)/clawt-log-queue.c \
	$(SRCDIR)/clawt-line-reader.c \
	$(SRCDIR)/clawt-backup.c \
	$(SRCDIR)/clawt-qr.c \
	$(SRCDIR)/config/clawt-config-schema.c \
	$(SRCDIR)/config/clawt-choices.c \
	$(SRCDIR)/config/clawt-appearance.c \
	$(SRCDIR)/config/clawt-revisions.c \
	$(SRCDIR)/config/clawt-fleet-pack.c \
	$(SRCDIR)/config/clawt-schema-render.c \
	$(SRCDIR)/config/clawt-secret-ref.c \
	$(SRCDIR)/config/clawt-secret-cache.c \
	$(SRCDIR)/core/clawt-event.c \
	$(SRCDIR)/core/clawt-notice-store.c \
	$(SRCDIR)/core/clawt-daemon.c \
	$(SRCDIR)/core/daemon-control.c \
	$(SRCDIR)/core/daemon-misc.c \
	$(SRCDIR)/core/daemon-agent-socket.c \
	$(SRCDIR)/core/daemon-agent.c \
	$(SRCDIR)/core/daemon-rename.c \
	$(SRCDIR)/core/daemon-memory.c \
	$(SRCDIR)/core/daemon-memory-review.c \
	$(SRCDIR)/core/daemon-sentinel.c \
	$(SRCDIR)/core/daemon-rescue.c \
	$(SRCDIR)/core/daemon-steps.c \
	$(SRCDIR)/core/daemon-mount.c \
	$(SRCDIR)/core/daemon-selinux.c \
	$(SRCDIR)/core/daemon-egress.c \
	$(SRCDIR)/core/daemon-broker.c \
	$(SRCDIR)/core/daemon-image.c \
	$(SRCDIR)/core/daemon-team.c \
	$(SRCDIR)/core/daemon-render.c \
	$(SRCDIR)/core/daemon-room.c \
	$(SRCDIR)/core/daemon-session.c \
	$(SRCDIR)/core/daemon-session-dir.c \
	$(SRCDIR)/core/daemon-session-fork.c \
	$(SRCDIR)/core/daemon-notice.c \
	$(SRCDIR)/core/daemon-provenance.c \
	$(SRCDIR)/core/daemon-turn.c \
	$(SRCDIR)/core/daemon-handoff.c \
	$(SRCDIR)/core/daemon-search.c \
	$(SRCDIR)/core/daemon-secret.c \
	$(SRCDIR)/core/daemon-policy.c \
	$(SRCDIR)/core/daemon-idle.c \
	$(SRCDIR)/core/daemon-teardown.c \
	$(SRCDIR)/core/daemon-browser.c \
	$(SRCDIR)/core/daemon-shared-computer.c \
	$(SRCDIR)/core/daemon-activity.c \
	$(SRCDIR)/core/daemon-mailbox.c \
	$(SRCDIR)/core/daemon-task.c \
	$(SRCDIR)/core/daemon-missing.c \
	$(SRCDIR)/core/daemon-read-ahead.c \
	$(SRCDIR)/core/daemon-task-scope.c \
	$(SRCDIR)/core/daemon-best-of.c \
	$(SRCDIR)/core/daemon-board.c \
	$(SRCDIR)/core/daemon-fresh.c \
	$(SRCDIR)/core/daemon-project.c \
	$(SRCDIR)/core/daemon-revisions.c \
	$(SRCDIR)/core/daemon-skill-tests.c \
	$(SRCDIR)/core/daemon-rehearsal.c \
	$(SRCDIR)/core/daemon-fleet.c \
	$(SRCDIR)/core/daemon-computer.c \
	$(SRCDIR)/core/daemon-usage.c \
	$(SRCDIR)/core/daemon-disk.c \
	$(SRCDIR)/core/daemon-screen.c \
	$(SRCDIR)/core/daemon-design.c \
	$(SRCDIR)/core/daemon-connector.c \
	$(SRCDIR)/core/daemon-integration.c \
	$(SRCDIR)/core/daemon-routine.c \
	$(SRCDIR)/core/daemon-wait.c \
	$(SRCDIR)/core/daemon-condition.c \
	$(SRCDIR)/core/daemon-condition-services.c \
	$(SRCDIR)/core/daemon-trigger.c \
	$(SRCDIR)/core/daemon-venture.c \
	$(SRCDIR)/core/daemon-venture-mirror.c \
	$(SRCDIR)/core/daemon-grok.c \
	$(SRCDIR)/core/daemon-provider-usage.c \
	$(SRCDIR)/core/daemon-ephemeral.c \
	$(SRCDIR)/core/daemon-office.c \
	$(SRCDIR)/core/daemon-office-custodial.c \
	$(SRCDIR)/core/daemon-office-generate.c \
	$(SRCDIR)/core/daemon-office-peers.c \
	$(SRCDIR)/core/daemon-federation.c \
	$(SRCDIR)/core/daemon-fed-words.c \
	$(SRCDIR)/core/daemon-config.c \
	$(SRCDIR)/core/daemon-skill.c \
	$(SRCDIR)/core/daemon-skill-proposal.c \
	$(SRCDIR)/core/daemon-step.c \
	$(SRCDIR)/core/daemon-reply-parts.c \
	$(SRCDIR)/core/daemon-reaction.c \
	$(SRCDIR)/core/daemon-ack.c \
	$(SRCDIR)/core/daemon-crosstalk.c \
	$(SRCDIR)/core/daemon-change-notes.c \
	$(SRCDIR)/core/daemon-media.c \
	$(SRCDIR)/core/daemon-inbox.c \
	$(SRCDIR)/core/daemon-mailserver.c \
	$(SRCDIR)/core/daemon-office-media.c \
	$(SRCDIR)/core/daemon-office-restyle.c \
	$(SRCDIR)/core/daemon-replay.c \
	$(SRCDIR)/core/daemon-untaken.c \
	$(SRCDIR)/core/daemon-rebuild.c \
	$(SRCDIR)/core/daemon-relaunch.c \
	$(SRCDIR)/core/daemon-matrix-verify.c \
	$(SRCDIR)/core/daemon-matrix-tools.c \
	$(SRCDIR)/core/daemon-tree.c \
	$(SRCDIR)/core/daemon-stuck.c \
	$(SRCDIR)/core/clawt-event-bus.c \
	$(SRCDIR)/core/clawt-event-log.c \
	$(SRCDIR)/core/clawt-sentinel.c \
	$(SRCDIR)/core/clawt-sd-notify.c \
	$(SRCDIR)/integration/clawt-connector.c \
	$(SRCDIR)/integration/clawt-connector-relay.c \
	$(SRCDIR)/integration/clawt-connector-bridge.c \
	$(SRCDIR)/integration/clawt-connector-repos.c \
	$(SRCDIR)/integration/clawt-connector-registry.c \
	$(SRCDIR)/integration/clawt-integration.c \
	$(SRCDIR)/integration/clawt-integration-field.c \
	$(SRCDIR)/integration/clawt-venture.c \
	$(SRCDIR)/integration/clawt-venture-query.c \
	$(SRCDIR)/integration/clawt-venture-bridge.c \
	$(SRCDIR)/integration/clawt-venture-mirror.c \
	$(SRCDIR)/integration/clawt-grok.c \
	$(SRCDIR)/integration/clawt-grok-store.c \
	$(SRCDIR)/integration/clawt-oauth.c \
	$(SRCDIR)/integration/clawt-mcp-auth.c \
	$(SRCDIR)/integration/clawt-mcp-http-client.c \
	$(SRCDIR)/integration/clawt-higgsfield-mcp.c \
	$(SRCDIR)/integration/clawt-connector-accounts.c \
	$(SRCDIR)/integration/clawt-broker.c \
	$(SRCDIR)/integration/clawt-matrix.c \
	$(SRCDIR)/integration/clawt-matrix-rtc.c \
	$(SRCDIR)/integration/clawt-matrix-auth.c \
	$(SRCDIR)/core/daemon-matrix-sso.c \
	$(SRCDIR)/integration/clawt-notify.c \
	$(SRCDIR)/config/clawt-config.c \
	$(SRCDIR)/config/clawt-config-render.c \
	$(SRCDIR)/config/clawt-model-fallback.c \
	$(SRCDIR)/computer/clawt-mount.c \
	$(SRCDIR)/computer/clawt-exchange.c \
	$(SRCDIR)/computer/clawt-image-catalog.c \
	$(SRCDIR)/link/clawt-link.c \
	$(SRCDIR)/link/clawt-link-server.c \
	$(SRCDIR)/ipc/clawt-ipc-proto.c \
	$(SRCDIR)/ipc/clawt-tailscale.c \
	$(SRCDIR)/ipc/clawt-tailscale-serve.c \
	$(SRCDIR)/ipc/clawt-ipc-server.c \
	$(SRCDIR)/ipc/clawt-client.c \
	$(SRCDIR)/ipc/clawt-client-attachment.c \
	$(SRCDIR)/ipc/clawt-connection.c \
	$(SRCDIR)/ipc/clawt-device-store.c \
	$(SRCDIR)/ipc/clawt-pair-uri.c \
	$(SRCDIR)/memory/clawt-memory.c \
	$(SRCDIR)/memory/clawt-memory-store.c \
	$(SRCDIR)/memory/clawt-memory-journal.c \
	$(SRCDIR)/memory/clawt-memory-scopes.c \
	$(SRCDIR)/memory/clawt-transcript-index.c \
	$(SRCDIR)/memory/clawt-summariser.c \
	$(SRCDIR)/memory/clawt-operator-profile.c \
	$(SRCDIR)/memory/clawt-memory-review.c \
	$(SRCDIR)/usage/clawt-usage.c \
	$(SRCDIR)/usage/clawt-agent-db.c \
	$(SRCDIR)/usage/clawt-provider-usage.c \
	$(SRCDIR)/usage/clawt-usage-ledger.c \
	$(SRCDIR)/usage/clawt-usage-spent.c \
	$(SRCDIR)/usage/clawt-usage-trace.c \
	$(SRCDIR)/usage/clawt-usage-chart.c \
	$(SRCDIR)/usage/clawt-task-sources.c \
	$(SRCDIR)/browser/clawt-browser.c \
	$(SRCDIR)/browser/clawt-secret-vault.c \
	$(SRCDIR)/browser/clawt-totp.c \
	$(SRCDIR)/mailbox/clawt-mailbox-item.c \
	$(SRCDIR)/mailbox/clawt-mailbox.c \
	$(SRCDIR)/mailbox/clawt-mailbox-router.c \
	$(SRCDIR)/mailbox/clawt-session-brief.c \
	$(SRCDIR)/mailbox/clawt-ack-check.c \
	$(SRCDIR)/agent/clawt-agent-runtime.c \
	$(SRCDIR)/agent/clawt-process-runtime.c \
	$(SRCDIR)/agent/clawt-embedded-runtime.c \
	$(SRCDIR)/agent/clawt-agent.c \
	$(SRCDIR)/agent/clawt-agent-manager.c \
	$(SRCDIR)/agent/clawt-session-clear.c \
	$(SRCDIR)/agent/clawt-matrix-state.c \
	$(SRCDIR)/agent/clawt-session-dir.c \
	$(SRCDIR)/agent/clawt-workspace.c \
	$(SRCDIR)/agent/clawt-file-plan.c \
	$(SRCDIR)/agent/clawt-avatar.c \
	$(SRCDIR)/agent/clawt-face.c \
	$(SRCDIR)/agent/clawt-team.c \
	$(SRCDIR)/agent/clawt-ephemeral-name.c \
	$(SRCDIR)/office/clawt-office-presence.c \
	$(SRCDIR)/office/clawt-office-world.c \
	$(SRCDIR)/office/clawt-office-director.c \
	$(SRCDIR)/office/clawt-office-pack.c \
	$(SRCDIR)/office/clawt-office-frames.c \
	$(SRCDIR)/office/clawt-office-view.c \
	$(SRCDIR)/office/clawt-office-camera.c \
	$(SRCDIR)/office/clawt-office-board.c \
	$(SRCDIR)/agent/clawt-agent-confine.c \
	$(SRCDIR)/agent/clawt-agent-launch.c \
	$(SRCDIR)/agent/clawt-agent-login.c \
	$(SRCDIR)/agent/clawt-agent-store.c \
	$(SRCDIR)/computer/clawt-exec-result.c \
	$(SRCDIR)/computer/clawt-computer-files.c \
	$(SRCDIR)/computer/clawt-sandbox.c \
	$(SRCDIR)/net/clawt-net-policy.c \
	$(SRCDIR)/net/clawt-egress-gate.c \
	$(SRCDIR)/net/clawt-egress-broker.c \
	$(SRCDIR)/federation/clawt-fleet-key.c \
	$(SRCDIR)/federation/clawt-fed-envelope.c \
	$(SRCDIR)/federation/clawt-fed-seal.c \
	$(SRCDIR)/federation/clawt-fed-grant.c \
	$(SRCDIR)/federation/clawt-fed-selector.c \
	$(SRCDIR)/federation/clawt-fed-invite.c \
	$(SRCDIR)/federation/clawt-fed-registry.c \
	$(SRCDIR)/federation/clawt-fed-transport.c \
	$(SRCDIR)/federation/clawt-fed-server.c \
	$(SRCDIR)/federation/clawt-fed-link.c \
	$(SRCDIR)/federation/clawt-fed-view.c \
	$(SRCDIR)/federation/clawt-fed-store.c \
	$(SRCDIR)/federation/clawt-fed-log.c \
	$(SRCDIR)/computer/clawt-observable.c \
	$(SRCDIR)/computer/clawt-screen.c \
	$(SRCDIR)/computer/clawt-saved-steps.c \
	$(SRCDIR)/computer/clawt-takeover.c \
	$(SRCDIR)/computer/clawt-observer.c \
	$(SRCDIR)/computer/clawt-computer.c \
	$(SRCDIR)/computer/clawt-exec-output.c \
	$(SRCDIR)/computer/clawt-null-computer.c \
	$(SRCDIR)/computer/clawt-host-computer.c \
	$(SRCDIR)/computer/clawt-display-server.c \
	$(SRCDIR)/computer/clawt-display-computer.c \
	$(SRCDIR)/computer/clawt-vnc-auth.c \
	$(SRCDIR)/computer/clawt-pod-bridge.c \
	$(SRCDIR)/computer/clawt-container-computer.c \
	$(SRCDIR)/computer/clawt-distrobox-computer.c \
	$(SRCDIR)/computer/clawt-container-limits.c \
	$(SRCDIR)/computer/clawt-container-seccomp.c \
	$(SRCDIR)/computer/clawt-container-usage.c \
	$(SRCDIR)/computer/clawt-selinux-level.c \
	$(SRCDIR)/computer/clawt-wake.c \
	$(SRCDIR)/computer/clawt-ssh-computer.c \
	$(SRCDIR)/computer/clawt-cloud-init.c \
	$(SRCDIR)/computer/clawt-vm-image.c \
	$(SRCDIR)/computer/clawt-vm-computer.c \
	$(SRCDIR)/computer/clawt-desktop.c \
	$(SRCDIR)/computer/clawt-guest-desktop.c \
	$(SRCDIR)/computer/clawt-desktop-relay.c \
	$(SRCDIR)/computer/clawt-computer-factory.c \
	$(SRCDIR)/chat/clawt-message.c \
	$(SRCDIR)/chat/clawt-reaction.c \
	$(SRCDIR)/chat/clawt-emoji.c \
	$(SRCDIR)/chat/clawt-mention.c \
	$(SRCDIR)/chat/clawt-turn-step.c \
	$(SRCDIR)/chat/clawt-activity.c \
	$(SRCDIR)/chat/clawt-chat-run.c \
	$(SRCDIR)/chat/clawt-chat-layout.c \
	$(SRCDIR)/chat/clawt-chat-fold.c \
	$(SRCDIR)/chat/clawt-open-target.c \
	$(SRCDIR)/decision/clawt-decision.c \
	$(SRCDIR)/decision/clawt-decision-store.c \
	$(SRCDIR)/decision/clawt-decision-view.c \
	$(SRCDIR)/decision/clawt-verify-prompt.c \
	$(SRCDIR)/chat/clawt-attachment.c \
	$(SRCDIR)/chat/clawt-preamble.c \
	$(SRCDIR)/chat/clawt-merge.c \
	$(SRCDIR)/chat/clawt-round.c \
	$(SRCDIR)/chat/clawt-markdown.c \
	$(SRCDIR)/chat/clawt-export.c \
	$(SRCDIR)/chat/clawt-history-pages.c \
	$(SRCDIR)/chat/clawt-loop-guard.c \
	$(SRCDIR)/chat/clawt-repeat-watch.c \
	$(SRCDIR)/chat/clawt-turn-watch.c \
	$(SRCDIR)/chat/clawt-busy-watch.c \
	$(SRCDIR)/chat/clawt-rescue.c \
	$(SRCDIR)/chat/clawt-steer-queue.c \
	$(SRCDIR)/chat/clawt-steer-policy.c \
	$(SRCDIR)/chat/clawt-crosstalk.c \
	$(SRCDIR)/chat/clawt-change.c \
	$(SRCDIR)/integration/clawt-media.c \
	$(SRCDIR)/inbox/clawt-inbox.c \
	$(SRCDIR)/point/clawt-point.c \
	$(SRCDIR)/point/clawt-point-settings.c \
	$(SRCDIR)/point/clawt-point-capture.c \
	$(SRCDIR)/point/clawt-point-gowl.c \
	$(SRCDIR)/point/clawt-point-portal.c \
	$(SRCDIR)/point/clawt-point-atspi.c \
	$(SRCDIR)/point/clawt-point-pipewire.c \
	$(SRCDIR)/point/clawt-point-shortcut.c \
	$(SRCDIR)/point/clawt-point-session.c \
	$(SRCDIR)/point/clawt-point-markup.c \
	$(SRCDIR)/view/clawt-view-tools.c \
	$(SRCDIR)/view/clawt-view-lease.c \
	$(SRCDIR)/view/clawt-view-desk.c \
	$(SRCDIR)/view/clawt-view-relay.c \
	$(SRCDIR)/view/clawt-view-host.c \
	$(SRCDIR)/call/clawt-call-media.c \
	$(SRCDIR)/call/clawt-call-line.c \
	$(SRCDIR)/call/clawt-call-transport.c \
	$(SRCDIR)/call/clawt-call-realtime.c \
	$(SRCDIR)/call/clawt-call-responder.c \
	$(SRCDIR)/call/clawt-call-portrait.c \
	$(SRCDIR)/call/clawt-call-speech.c \
	$(SRCDIR)/call/clawt-call-engine.c \
	$(SRCDIR)/call/clawt-call-pipe.c \
	$(SRCDIR)/call/clawt-call-phone.c \
	$(SRCDIR)/call/clawt-call-source.c \
	$(SRCDIR)/call/clawt-call-models.c \
	$(SRCDIR)/call/clawt-call.c \
	$(SRCDIR)/call/clawt-call-check.c \
	$(SRCDIR)/call/clawt-call-helper.c \
	$(SRCDIR)/inbox/clawt-inbox-store.c \
	$(SRCDIR)/inbox/clawt-inbox-backend.c \
	$(SRCDIR)/inbox/clawt-inbox-agentmail.c \
	$(SRCDIR)/inbox/clawt-inbox-jmap.c \
	$(SRCDIR)/inbox/clawt-inbox-service.c \
	$(SRCDIR)/inbox/clawt-mailserver.c \
	$(SRCDIR)/office/clawt-office-sheet.c \
	$(SRCDIR)/office/clawt-office-face.c \
	$(SRCDIR)/office/clawt-office-restyle.c \
	$(SRCDIR)/office/clawt-office-body.c \
	$(SRCDIR)/chat/clawt-draft-store.c \
	$(SRCDIR)/chat/clawt-room.c \
	$(SRCDIR)/chat/clawt-room-manager.c \
	$(SRCDIR)/chat/clawt-read-store.c \
	$(SRCDIR)/chat/clawt-session-store.c \
	$(SRCDIR)/task/clawt-cron.c \
	$(SRCDIR)/task/clawt-task.c \
	$(SRCDIR)/task/clawt-task-manager.c \
	$(SRCDIR)/task/clawt-task-scope.c \
	$(SRCDIR)/task/clawt-board.c \
	$(SRCDIR)/task/clawt-roster.c \
	$(SRCDIR)/task/clawt-provenance.c \
	$(SRCDIR)/task/clawt-provenance-git.c \
	$(SRCDIR)/task/clawt-git-confine.c \
	$(SRCDIR)/task/clawt-rehearsal.c \
	$(SRCDIR)/task/clawt-stuck-watch.c \
	$(SRCDIR)/task/clawt-handoff.c \
	$(SRCDIR)/task/clawt-handoff-store.c \
	$(SRCDIR)/task/clawt-task-store.c \
	$(SRCDIR)/task/clawt-task-checkout.c \
	$(SRCDIR)/task/clawt-project.c \
	$(SRCDIR)/task/clawt-routine-runner.c \
	$(SRCDIR)/task/clawt-routine-condition.c \
	$(SRCDIR)/task/clawt-routine-calendar.c \
	$(SRCDIR)/task/clawt-incident.c \
	$(SRCDIR)/wait/clawt-wait.c \
	$(SRCDIR)/wait/clawt-condition.c \
	$(SRCDIR)/wait/clawt-condition-eval.c \
	$(SRCDIR)/wait/clawt-condition-leaves.c \
	$(SRCDIR)/wait/clawt-wait-manager.c \
	$(SRCDIR)/trigger/clawt-trigger-event.c \
	$(SRCDIR)/trigger/clawt-trigger-provider.c \
	$(SRCDIR)/trigger/clawt-trigger.c \
	$(SRCDIR)/trigger/clawt-trigger-store.c \
	$(SRCDIR)/trigger/clawt-webhook-ingress.c \
	$(SRCDIR)/plugin/clawt-param-info.c \
	$(SRCDIR)/plugin/clawt-plugin.c \
	$(SRCDIR)/plugin/clawt-plugin-manager.c \
	$(SRCDIR)/plugin/clawt-pod-module.c \
	$(SRCDIR)/plugin/clawt-automation.c \
	$(SRCDIR)/interfaces/clawt-event-handler.c \
	$(SRCDIR)/interfaces/clawt-tool-provider.c \
	$(SRCDIR)/interfaces/clawt-computer-provider.c \
	$(SRCDIR)/interfaces/clawt-integration-provider.c \
	$(SRCDIR)/mcp/clawt-mcp-directory.c \
	$(SRCDIR)/mcp/clawt-mcp-relay.c \
	$(SRCDIR)/mcp/clawt-mcp-relay-child.c \
	$(SRCDIR)/mcp/clawt-mcp-result.c \
	$(SRCDIR)/mcp/clawt-mcp-app.c \
	$(SRCDIR)/mcp/clawt-mcp-app-call.c \
	$(SRCDIR)/mcp/clawt-mcp-socket.c \
	$(SRCDIR)/mcp/clawt-tool-arguments.c \
	$(SRCDIR)/mcp/clawt-mcp-tools.c \
	$(SRCDIR)/skill/clawt-skill.c \
	$(SRCDIR)/skill/clawt-skill-scan.c \
	$(SRCDIR)/skill/clawt-skill-library.c \
	$(SRCDIR)/skill/clawt-skill-binding.c \
	$(SRCDIR)/skill/clawt-skill-provision.c \
	$(SRCDIR)/skill/clawt-skill-bundled.c \
	$(SRCDIR)/policy/clawt-policy.c \
	$(SRCDIR)/skill/clawt-skill-commands.c \
	$(SRCDIR)/skill/clawt-skill-proposal.c \
	$(SRCDIR)/ai/clawt-model-catalog.c \
	$(SRCDIR)/ai/clawt-agent-designer.c \
	$(SRCDIR)/ai/clawt-ai-run.c \
	$(SRCDIR)/teach/clawt-teach-trace.c \
	$(SRCDIR)/teach/clawt-teach-recorder.c \
	$(SRCDIR)/teach/clawt-agent-trace-recorder.c \
	$(SRCDIR)/teach/clawt-gowl-demo-recorder.c \
	$(SRCDIR)/teach/clawt-guest-demo-recorder.c \
	$(SRCDIR)/teach/clawt-skill-synthesizer.c \
	$(SRCDIR)/core/daemon-teach.c \
	$(SRCDIR)/core/clawt-update.c \
	$(SRCDIR)/agent/clawt-hold.c \
	$(SRCDIR)/core/daemon-hold.c \
	$(SRCDIR)/core/daemon-drain.c \
	$(SRCDIR)/core/daemon-held.c \
	$(SRCDIR)/core/daemon-device.c \
	$(SRCDIR)/core/daemon-view.c \
	$(SRCDIR)/core/daemon-call.c \
	$(SRCDIR)/core/daemon-call-matrix.c \
	$(SRCDIR)/core/daemon-call-ring.c \
	$(SRCDIR)/core/daemon-attachment.c \
	$(SRCDIR)/core/daemon-automation.c

# Object files
LIB_OBJECTS = $(patsubst $(SRCDIR)/%.c,$(OBJDIR)/%.o,$(LIB_SOURCES))

# Test files
TEST_SOURCES = $(wildcard $(TESTDIR)/test-*.c)

# tests/test-lrgui-*.c link libregnum (they lay out real widgets and load
# real theme documents), so they exist only in an LRG_BACKEND=1 build.
# Everything else about the lrg client -- its models -- is tested in
# test-lrg-models*.c, which needs no libregnum and always runs.
ifneq ($(LRG_AVAILABLE),1)
TEST_SOURCES := $(filter-out $(TESTDIR)/test-lrgui-%,$(TEST_SOURCES))
endif

TEST_BINARIES = $(patsubst $(TESTDIR)/%.c,$(OUTDIR)/tests/%,$(TEST_SOURCES))

# ============================================================
# Phases
#
# Serialized on purpose.  Recursive dep sub-makes race the jobserver, and
# libreclaw's own build already documents why its module step has to run
# alone; we inherit that by calling into it rather than reimplementing it.
# ============================================================
.PHONY: all  ## Build the library, both daemons' worth of binaries, both clients, plugins
all:
	@$(MAKE) --no-print-directory check-submodules
	@$(MAKE) --no-print-directory deps
	@$(MAKE) --no-print-directory all-impl

.PHONY: all-impl  ## @internal
all-impl: gsurf-bin $(OUTDIR)/clawt-version.h shared static daemon cli mcp-server relay reader call-helper \
          gtk web lrg office $(PROJECT_NAME)-1.0.pc plugins pod-modules gir matrix-peer

# ── gsurf (GSURF=1) ───────────────────────────────────────────────────
#
# Checks GSURF_DIR's version and builds its binary when it is missing.
# Never rebuilt when present: it is somebody's browser, built with their
# own options, and clawtilla only runs it.  A no-op without GSURF=1.
.PHONY: gsurf-bin  ## With GSURF=1: check GSURF_DIR's gsurf and build it if missing
gsurf-bin:
ifeq ($(GSURF),1)
	@tools/clawt-gsurf-check.sh "$(GSURF_DIR)" "$(GSURF_MIN_VERSION)" "$(MAKE)"
else
	@true
endif

# ── Submodule freshness ───────────────────────────────────────────────
#
# Warns when deps/libreclaw is checked out behind the commit this tree
# records.  Being ahead is fine and stays silent: that is what a dep under
# active development looks like, and we are actively developing libreclaw.
.PHONY: check-submodules  ## Warn when deps/libreclaw is behind the recorded commit
check-submodules:
	@if [ ! -f $(LIBRECLAW_DIR)/Makefile ]; then \
		echo "error: deps/libreclaw is not checked out."; \
		echo "       run: git submodule update --init --recursive"; \
		exit 1; \
	fi
	@recorded=$$(git ls-tree HEAD $(LIBRECLAW_DIR) 2>/dev/null | awk '{print $$3}'); \
	actual=$$(git -C $(LIBRECLAW_DIR) rev-parse HEAD 2>/dev/null); \
	if [ -n "$$recorded" ] && [ -n "$$actual" ] && [ "$$recorded" != "$$actual" ]; then \
		if git -C $(LIBRECLAW_DIR) merge-base --is-ancestor "$$actual" "$$recorded" 2>/dev/null; then \
			echo "warning: deps/libreclaw is BEHIND the recorded commit."; \
			echo "         run: git submodule update --init --recursive"; \
		fi; \
	fi

# ── Bundled dependency: libreclaw ─────────────────────────────────────
#
# One recursive make builds libreclaw's library, its five bundled dep
# archives and the podomation loadable modules.  Its `static` target alone
# builds none of those, so we ask for `all`.  Always DEBUG=0: deps use
# release output regardless of our own build type, as libreclaw does.
#
# ASAN=0 and UBSAN=0 for the same reason, and they are not decoration.
# A command-line variable is passed down to every sub-make, so
# `make DEBUG=1 ASAN=1` built libreclaw's *release* tree -- the one
# LIBRECLAW_OUTDIR points at unconditionally -- with the sanitizer
# linked in.  The next ordinary `make` then died in libreclaw's own GIR
# scanner, which runs a binary it has just linked: "ASan runtime does not
# come first in initial library list".  One documented command left the
# tree unable to build until somebody worked out to clean the dep.
#
# The dep archives are file targets with no prerequisites in libreclaw's
# Makefile, so an archive that exists is never rebuilt -- moving the pin
# to libreclaw v0.39.3 (htmx-glib v1.0.1) linked the v1.0.0 archive
# still on disk, and two web tests failed until `make clean-deps`.
# DEPS_STAMP records the commit of deps/libreclaw and of every
# submodule under it that the archives were built from; when that list
# changes, every dep is cleaned first.  Written only after the build
# succeeded.  See tools/clawt-deps-stamp.sh.
#
# MATRIX_GLIB (config.mk, 1 by default) is passed down: with 1, libreclaw also builds
# matrix-glib and links the encrypted Matrix channel into its *executable*
# -- the one the process runtime runs -- and nothing of it into liblc,
# which is all clawtillad links (tests/test-clawtillad-no-matrix-glib.sh).
# The flag is part of the stamp (DEPS_FLAGS), because libreclaw's own
# build would keep the executable it built under the other setting.
#
# MATRIX_GLIB=1 is the default since 0.94.0 (VENTURE #717), which made
# cargo, rustc, SQLCipher, libsecret and OpenSSL build dependencies of a
# plain `make`.  matrix-deps-check refuses before anything is cleaned or
# built when one is missing, naming its package and MATRIX_GLIB=0 --
# otherwise the first sign was a pkg-config or cargo error a minute in,
# three sub-makes down.
.PHONY: matrix-deps-check  ## Check the encrypted Matrix channel's build dependencies (MATRIX_GLIB=1)
matrix-deps-check:
	@$(if $(filter 1,$(MATRIX_GLIB)),bash $(TOOLSDIR)/clawt-matrix-deps-check.sh,:)

.PHONY: deps  ## Build deps/libreclaw and its bundled dependencies (MATRIX_GLIB=1, the default: also matrix-glib)
deps: matrix-deps-check
	@echo "Building libreclaw and its dependencies..."
	@CLAWT_DEPS_FLAGS="$(DEPS_FLAGS)" bash $(TOOLSDIR)/clawt-deps-stamp.sh check $(LIBRECLAW_DIR) $(DEPS_STAMP) || \
		$(MAKE) --no-print-directory clean-deps
	$(MAKE) -C $(LIBRECLAW_DIR) all DEBUG=0 ASAN=0 UBSAN=0 MATRIX_GLIB=$(MATRIX_GLIB)
	@CLAWT_DEPS_FLAGS="$(DEPS_FLAGS)" bash $(TOOLSDIR)/clawt-deps-stamp.sh write $(LIBRECLAW_DIR) $(DEPS_STAMP)

$(LIBRECLAW_STATIC):
	@$(MAKE) --no-print-directory deps

# ── The live Matrix test's second client (VENTURE #730) ───────────────
#
# tests/test-matrix-live-integration.sh verifies an agent's device against
# a real homeserver, and somebody has to stand on the other side of the
# emoji.  clawt-matrix-peer is that somebody: a small client on the same
# matrix-glib the agent's libreclaw runs, from the archives deps already
# built (MATRIX_GLIB=1), so nothing is installed and nothing is fetched.
#
# Built with every `make all` when MATRIX_GLIB=1, so a libreclaw bump that
# changes matrix-glib's API breaks the build rather than the next live run
# months later.  Its own flags, not CFLAGS: the archives are release
# builds without a sanitizer, and an ASan peer would gain nothing.
#
# In $(OUTDIR)/integration/, never $(OUTDIR) itself: it links SQLCipher
# and matrix-glib, and tests/test-clawtillad-no-matrix-glib.sh refuses any
# ELF file at the top of the build directory that does.
#
# It can call the agent too (clawt-matrix-peer-call.c), for
# tests/test-call-matrix-integration.sh; clawt-speech-mock is that test's
# speech service.
MATRIX_PEER          = $(OUTDIR)/integration/clawt-matrix-peer
SPEECH_MOCK          = $(OUTDIR)/integration/clawt-speech-mock
MATRIX_PEER_GLIB_DIR = $(LIBRECLAW_DIR)/deps/matrix-glib
MATRIX_PEER_ORM_DIR  = $(MATRIX_PEER_GLIB_DIR)/deps/orm-glib
MATRIX_PEER_ARCHIVES = $(MATRIX_PEER_GLIB_DIR)/build/release/libmatrix-glib-rtc-1.0.a \
                       $(MATRIX_PEER_GLIB_DIR)/build/release/libmatrix-glib-1.0.a \
                       $(wildcard $(MATRIX_PEER_ORM_DIR)/build/release/liborm-glib-*.a) \
                       $(MATRIX_PEER_GLIB_DIR)/build/cargo/release/libmvz.a
MATRIX_PEER_PKGS     = glib-2.0 gobject-2.0 gio-2.0 gio-unix-2.0 gmodule-2.0 \
                       libsoup-3.0 json-glib-1.0 libsecret-1 \
                       gstreamer-1.0 gstreamer-base-1.0 gstreamer-app-1.0 \
                       gstreamer-audio-1.0 gstreamer-rtp-1.0 \
                       gstreamer-sdp-1.0 gstreamer-webrtc-1.0
MATRIX_PEER_CFLAGS   = $(CSTD) $(WARNINGS) -O2 -g \
                       -I$(MATRIX_PEER_GLIB_DIR)/src -I$(MATRIX_PEER_GLIB_DIR)/build/release \
                       -I$(MATRIX_PEER_GLIB_DIR)/src/rtc \
                       -I$(MATRIX_PEER_ORM_DIR)/src \
                       $(patsubst -I/%,-isystem /%,$(shell pkg-config --cflags $(MATRIX_PEER_PKGS) 2>/dev/null))
# SQLCipher and libcrypto first, as libreclaw's MATRIX_LINK does, so
# libsqlcipher answers every sqlite3_* lookup; then what the vodozemac
# shim (a Rust staticlib) needs from the system.
MATRIX_PEER_LIBS     = -Wl,--start-group $(MATRIX_PEER_ARCHIVES) -Wl,--end-group \
                       $(shell pkg-config --libs sqlcipher libcrypto 2>/dev/null) \
                       $(shell pkg-config --libs $(MATRIX_PEER_PKGS) 2>/dev/null) \
                       -lgcc_s -lutil -lrt -lpthread -lm -ldl -lc

.PHONY: matrix-peer  ## Build the live Matrix test's second client (MATRIX_GLIB=1; a no-op otherwise)
ifeq ($(MATRIX_GLIB),1)
matrix-peer: $(MATRIX_PEER) $(SPEECH_MOCK)
else
matrix-peer:
	@true
endif

MATRIX_PEER_SOURCES  = tests/integration/clawt-matrix-peer.c \
                       tests/integration/clawt-matrix-peer-call.c

$(MATRIX_PEER): $(MATRIX_PEER_SOURCES) tests/integration/clawt-matrix-peer-call.h $(MATRIX_PEER_ARCHIVES) | $(OUTDIR)
	@mkdir -p $(@D)
	$(CC) $(MATRIX_PEER_CFLAGS) $(MATRIX_PEER_SOURCES) -o $@ $(MATRIX_PEER_LIBS)

$(SPEECH_MOCK): tests/integration/clawt-speech-mock.c | $(OUTDIR)
	@mkdir -p $(@D)
	$(CC) $(CSTD) $(WARNINGS) -O2 -g $(shell pkg-config --cflags libsoup-3.0 json-glib-1.0 2>/dev/null) $< -o $@ $(shell pkg-config --libs libsoup-3.0 json-glib-1.0 2>/dev/null) -lm

# ── podomation modules ────────────────────────────────────────────────
#
# libreclaw builds these; we make them reachable from an uninstalled
# clawtilla by putting them where the binaries are.  Without it, `container`
# and `vm_virtmanager` are missing for anyone running out of a checkout --
# which is everyone until the first `make install` -- and starting a
# container agent fails with a path that has never existed on the machine.
#
# A symlink rather than a copy: there are over a hundred modules, and a copy
# goes stale the moment a dep is rebuilt.
.PHONY: pod-modules  ## Link libreclaw's podomation modules into the build tree
pod-modules: | $(OUTDIR)
	@if [ -d "$(CLAWT_POD_MODULE_DIR)" ]; then \
		ln -sfn "$(abspath $(CLAWT_POD_MODULE_DIR))" \
			"$(OUTDIR)/pod-modules"; \
	else \
		echo "note: $(CLAWT_POD_MODULE_DIR) does not exist yet;"; \
		echo "      container and vm computers will be unavailable."; \
	fi

# ── Generated headers ─────────────────────────────────────────────────
#
# config.mk is a prerequisite, not just the template: the version numbers
# live there.  Without it a version bump relinks the library under the new
# soname while the header keeps reporting the old numbers, so
# CLAWT_CHECK_VERSION returns FALSE for a version the library genuinely is
# -- and keeps doing so across rebuilds.  libreclaw had exactly this bug;
# it is fixed there too.
$(OUTDIR)/clawt-version.h: $(SRCDIR)/clawt-version.h.in config.mk | $(OUTDIR)
	@echo "Generating clawt-version.h..."
	@sed -e 's/@VERSION_MAJOR@/$(VERSION_MAJOR)/g' \
	     -e 's/@VERSION_MINOR@/$(VERSION_MINOR)/g' \
	     -e 's/@VERSION_MICRO@/$(VERSION_MICRO)/g' \
	     $< > $@

# Embed data/default-config.yaml into a generated C header at build time.
# The awk script escapes backslashes and double-quotes, then wraps each
# line in a C string literal so the CLI can #include it directly and serve
# it from --generate-config without reading a file at runtime.
DEFAULT_CONFIG_SRC = $(DATADIR_SRC)/default-config.yaml
DEFAULT_CONFIG_H   = $(OUTDIR)/clawt-default-config.h

$(DEFAULT_CONFIG_H): $(DEFAULT_CONFIG_SRC) | $(OUTDIR)
	@echo "Generating $(notdir $@) from $(DEFAULT_CONFIG_SRC)..."
	@printf 'static const gchar default_config_yaml[] =\n' > $@
	@awk '{ gsub(/\\/, "\\\\"); gsub(/"/, "\\\""); printf "    \"%s\\n\"\n", $$0 }' $< >> $@
	@printf '    ;\n' >> $@

# The bundled skills (data/skills/<name>/...), embedded so the daemon can
# install them into skills.dir without knowing where data was installed.
# Every file under data/skills is one: the /clawtilla skill's reference
# is partly generated (`make config-files`), so a hand list here would
# miss a section the schema gained.
BUNDLED_SKILL_FILES = $(sort $(shell find $(DATADIR_SRC)/skills -type f \
	\( -name '*.md' -o -name '*.sh' \) 2>/dev/null))
BUNDLED_SKILLS_H = $(OUTDIR)/clawt-bundled-skills.h

$(BUNDLED_SKILLS_H): $(BUNDLED_SKILL_FILES) tools/clawt-embed-files.sh | $(OUTDIR)
	@echo "Generating $(notdir $@) from data/skills..."
	@bash tools/clawt-embed-files.sh $@ $(DATADIR_SRC)/skills $(BUNDLED_SKILL_FILES)

$(OBJDIR)/skill/clawt-skill-bundled.o: $(BUNDLED_SKILLS_H)

# Every library object needs the version header and the dep archives first.
$(LIB_OBJECTS): $(OUTDIR)/clawt-version.h $(LIBRECLAW_STATIC)

# ============================================================
# Library
# ============================================================
.PHONY: shared  ## Build the shared library only
.PHONY: static  ## Build the static library only
shared: $(LIB_SHARED)
static: $(LIB_STATIC)

$(LIB_STATIC): $(LIB_OBJECTS) | $(OUTDIR)
	@echo "Creating static library..."
	$(AR) rcs $@ $(LIB_OBJECTS)

$(LIB_SHARED): $(LIB_OBJECTS) | $(OUTDIR)
	@echo "Creating shared library..."
	$(CC) -shared -Wl,-soname,$(LIB_SONAME) -o $@ $(LIB_OBJECTS) $(LDFLAGS)
	@ln -sf $(notdir $(LIB_SHARED)) $(OUTDIR)/$(LIB_SONAME)
	@ln -sf $(LIB_SONAME) $(OUTDIR)/$(LIB_NAME).so

# ============================================================
# Clients
# ============================================================
DAEMON_SRCDIR = clients/daemon
CLI_SRCDIR    = clients/cli
MCP_SRCDIR    = clients/mcp
GTK_SRCDIR    = clients/gtk
WEB_SRCDIR    = clients/web
LRG_SRCDIR    = clients/lrg

DAEMON_SOURCES = $(wildcard $(DAEMON_SRCDIR)/*.c)
CLI_SOURCES    = $(wildcard $(CLI_SRCDIR)/*.c)
MCP_SOURCES    = $(wildcard $(MCP_SRCDIR)/*.c)
GTK_SOURCES    = $(wildcard $(GTK_SRCDIR)/*.c)
# The zoom table is shared with clawtilla-lrg and is not a library type:
# gir --warn-error rejects an unregistered record in libclawt.
GTK_SOURCES   += clients/clawt-zoom.c
# The Schedule page's rows are the lrg model, compiled in here too so
# GTK and lrg cannot disagree about a card.  It includes no libregnum.
GTK_SOURCES   += $(LRG_SRCDIR)/lrg-schedule-model.c
GTK_SOURCES   += $(LRG_SRCDIR)/lrg-condition-model.c
# The agent board's rows.  Web parses the same reply itself and is not
# linked to this file.
GTK_SOURCES   += $(LRG_SRCDIR)/lrg-board-model.c
# A waiting Fleet row.  The cost page draws clawt_lrg_fleet_waiting_text()
# and nothing of its own; the rest of this file is the lrg client's.
GTK_SOURCES   += $(LRG_SRCDIR)/lrg-fleet-model.c
WEB_SOURCES    = $(wildcard $(WEB_SRCDIR)/*.c)
# The Schedule page draws the same cards as GTK and lrg: one model.
WEB_SOURCES   += $(LRG_SRCDIR)/lrg-schedule-model.c
LRG_SOURCES    = $(wildcard $(LRG_SRCDIR)/*.c)
# Same zoom table the GTK client links.  See the note on GTK_SOURCES.
LRG_SOURCES   += clients/clawt-zoom.c
OFFICE_SRCDIR  = clients/office
# The scene and the feed are shared with the lrg client's Office view;
# main.c is clawtilla-office's own.
OFFICE_SHARED_SOURCES = $(OFFICE_SRCDIR)/office-scene.c $(OFFICE_SRCDIR)/office-feed.c
ifeq ($(OFFICE),1)
LRG_SOURCES   += $(OFFICE_SHARED_SOURCES)
LRG_CFLAGS    += -DCLAWT_HAVE_OFFICE=1 -I$(OFFICE_SRCDIR)
endif
# The page models are plain C over JSON and libclawt -- no libregnum
# header -- so tests/test-lrg-models.c links them into every `make test`,
# with or without LRG_BACKEND.
LRG_MODEL_SOURCES = $(wildcard $(LRG_SRCDIR)/*-model.c)

# Where `make web-smoke` looks, and which agent it pokes.
#
# Both are deliberately empty here.  tools/clawt-web-smoke.sh holds the
# defaults and this reads them, because the two were written down
# separately and disagreed -- 8790 here against 8801 there -- so running
# the script by hand and running it through make asked two different
# servers.  Passed through the environment rather than as positional
# arguments so that setting only WEB_SMOKE_AGENT does not slide the
# agent id into the URL's place.
WEB_SMOKE_URL   ?=
WEB_SMOKE_AGENT ?=

#
# test-web-render.c #includes the web client's renderers, because they
# live in a binary rather than in libclawt. The generic test rule cannot
# see that, so without this a change to web-ui.c leaves the test binary
# untouched and passing -- which is the same "make does not relink"
# failure this project has been caught by before, one directory over.
#


# Include common rules
include rules.mk

# The lrg client's page models are #included by tests/test-lrg-models-*.c
# (no libregnum needed), for the reason test-web-render includes the web
# renderers: the generic rule cannot see them, and a change to a model
# must relink the test that checks it.
$(OUTDIR)/tests/test-lrg-models: $(LRG_MODEL_SOURCES) \
        $(wildcard $(LRG_SRCDIR)/*-model.h)
$(OUTDIR)/tests/test-lrg-models-%: $(LRG_MODEL_SOURCES) \
        $(wildcard $(LRG_SRCDIR)/*-model.h)

# test-routine-cli.c #includes clients/cli/routine.c. The generic rule
# compiles only the test file, so the header path and the dependency
# are named here: a change to the builder must relink the test.
$(OUTDIR)/tests/test-routine-cli: $(CLI_SRCDIR)/routine.c \
        $(CLI_SRCDIR)/routine.h
$(OUTDIR)/tests/test-routine-cli: CFLAGS += -I$(CLI_SRCDIR)

# test-matrix-verify.c #includes clients/cli/matrix-verify.c, to run
# `matrix verify --wait`'s follow against the daemon (VENTURE #716).
$(OUTDIR)/tests/test-matrix-verify: $(CLI_SRCDIR)/matrix-verify.c \
        $(CLI_SRCDIR)/matrix-verify.h
$(OUTDIR)/tests/test-matrix-verify: CFLAGS += -I$(CLI_SRCDIR)

# The libregnum-linked tests compile the whole client except main.c into
# themselves: they build pages against a canvas with no window, which is
# the client's own code and not a copy of it.  The client's shared code
# is linked with libregnum's yaml-glib, like the binary (see config.mk).
LRG_CLIENT_SOURCES = $(filter-out $(LRG_SRCDIR)/main.c,$(LRG_SOURCES))

ifeq ($(LRG_AVAILABLE),1)
$(OUTDIR)/tests/test-lrgui-%: $(TESTDIR)/test-lrgui-%.c $(LRG_CLIENT_SOURCES) \
        $(wildcard $(LRG_SRCDIR)/*.h) $(LIB_STATIC) $(LRG_LIB) \
        $(BUILD_FLAGS_STAMP) | $(OUTDIR)/tests lrg-lib
	$(CC) $(CFLAGS) $(LRG_CFLAGS) -I$(SRCDIR) -I$(TESTDIR) -I$(LRG_SRCDIR) \
		-DCLAWT_TEST_FIXTURES='"$(CURDIR)/$(TESTDIR)/fixtures"' \
		-DCLAWT_TEST_SRCDIR='"$(CURDIR)"' \
		$< $(LRG_CLIENT_SOURCES) -o $@ $(LIB_STATIC) $(LRG_LDFLAGS)
endif

# test-web-app.c #includes the web client's state, for the same reason.
$(OUTDIR)/tests/test-web-app: $(WEB_SRCDIR)/web-app.c $(WEB_SRCDIR)/web-files.c \
                              $(WEB_SRCDIR)/web-pages.h $(WEB_SRCDIR)/clawt-web.h

# test-web-pages.c is linked with the whole web client except main.c, and
# sends it HTTP: what a handler reads and what a page says back are not in
# any one file a test could #include.
WEB_CLIENT_SOURCES = $(filter-out $(WEB_SRCDIR)/main.c,$(WEB_SOURCES))

$(OUTDIR)/tests/test-web-pages: $(TESTDIR)/test-web-pages.c \
        $(WEB_CLIENT_SOURCES) $(wildcard $(WEB_SRCDIR)/*.h) $(LIB_STATIC) \
        $(BUILD_FLAGS_STAMP) | $(OUTDIR)/tests
	$(CC) $(CFLAGS) -I$(SRCDIR) -I$(TESTDIR) -I$(WEB_SRCDIR) -I$(LRG_SRCDIR) \
		-DCLAWT_TEST_SRCDIR='"$(CURDIR)"' \
		$< $(WEB_CLIENT_SOURCES) -o $@ $(LIB_STATIC) $(LDFLAGS)

# test-attachment-transfer.c #includes them too, for the composer's path.
$(OUTDIR)/tests/test-attachment-transfer: $(WEB_SRCDIR)/web-app.c \
                              $(WEB_SRCDIR)/web-files.c \
                              $(WEB_SRCDIR)/web-pages.h $(WEB_SRCDIR)/clawt-web.h

# test-office-feed.c #includes the feed, which is not in libclawt.
$(OUTDIR)/tests/test-office-feed: $(OFFICE_SRCDIR)/office-feed.c \
                                  $(OFFICE_SRCDIR)/office-feed.h

# test-web-office.c #includes the office view and what it is drawn with.
$(OUTDIR)/tests/test-web-office: $(WEB_SRCDIR)/web-office-view.c \
                                 $(WEB_SRCDIR)/web-app.c $(WEB_SRCDIR)/web-files.c \
                                 $(WEB_SRCDIR)/web-ui.c $(WEB_SRCDIR)/web-style.c \
                                 $(WEB_SRCDIR)/web-ui.h $(WEB_SRCDIR)/web-pages.h \
                                 $(WEB_SRCDIR)/clawt-web.h

# test-web-schedule.c #includes the Schedule page, the lrg model it draws
# cards from, and what the page is drawn with, for the same reason.
$(OUTDIR)/tests/test-web-schedule: $(WEB_SRCDIR)/web-schedule.c \
                                   $(LRG_SRCDIR)/lrg-schedule-model.c \
                                   $(LRG_SRCDIR)/clawt-lrg-schedule-model.h \
                                   $(WEB_SRCDIR)/web-app.c $(WEB_SRCDIR)/web-files.c \
                                   $(WEB_SRCDIR)/web-ui.c $(WEB_SRCDIR)/web-style.c \
                                   $(WEB_SRCDIR)/web-ui.h $(WEB_SRCDIR)/web-pages.h \
                                   $(WEB_SRCDIR)/clawt-web.h

# test-web-routines-conditional.c #includes the conditional routine
# builder, what it is drawn with, and the CLI's routine.c, so the form and
# `clawtilla routine add` can be asked for the same routine and compared.
$(OUTDIR)/tests/test-web-routines-conditional: \
                                   $(WEB_SRCDIR)/web-guard.c \
                                   $(WEB_SRCDIR)/web-guard.h \
                                   $(WEB_SRCDIR)/web-routine-builder.c \
                                   $(CLI_SRCDIR)/routine.c \
                                   $(CLI_SRCDIR)/routine.h \
                                   $(WEB_SRCDIR)/web-app.c $(WEB_SRCDIR)/web-files.c \
                                   $(WEB_SRCDIR)/web-ui.c $(WEB_SRCDIR)/web-style.c \
                                   $(WEB_SRCDIR)/web-ui.h $(WEB_SRCDIR)/web-pages.h \
                                   $(WEB_SRCDIR)/clawt-web.h
$(OUTDIR)/tests/test-web-routines-conditional: CFLAGS += -I$(CLI_SRCDIR)

# test-web-fleet.c #includes the Fleet sidebar and what it is drawn with
# -- and the Spend page, whose body the view dispatch names.
$(OUTDIR)/tests/test-web-fleet: $(WEB_SRCDIR)/web-fleet.c \
                                $(WEB_SRCDIR)/web-spend.c \
                                $(WEB_SRCDIR)/web-app.c $(WEB_SRCDIR)/web-files.c \
                                $(WEB_SRCDIR)/web-ui.c $(WEB_SRCDIR)/web-style.c \
                                $(WEB_SRCDIR)/web-ui.h $(WEB_SRCDIR)/web-pages.h \
                                $(WEB_SRCDIR)/clawt-web.h

# test-web-matrix-verify.c #includes the verification pages and what they
# are drawn with (VENTURE #476), with the Fleet sidebar the form helpers
# live in.
$(OUTDIR)/tests/test-web-matrix-verify: $(WEB_SRCDIR)/web-matrix-verify.c \
                                $(WEB_SRCDIR)/web-fleet.c \
                                $(WEB_SRCDIR)/web-spend.c \
                                $(WEB_SRCDIR)/web-app.c $(WEB_SRCDIR)/web-files.c \
                                $(WEB_SRCDIR)/web-ui.c $(WEB_SRCDIR)/web-style.c \
                                $(WEB_SRCDIR)/web-ui.h $(WEB_SRCDIR)/web-pages.h \
                                $(WEB_SRCDIR)/clawt-web.h

# test-web-verify-prompt.c #includes the Matrix verification prompt and
# what it is drawn with (VENTURE #716).
$(OUTDIR)/tests/test-web-verify-prompt: $(WEB_SRCDIR)/web-verify-prompt.c \
                                $(WEB_SRCDIR)/web-app.c $(WEB_SRCDIR)/web-files.c \
                                $(WEB_SRCDIR)/web-ui.c $(WEB_SRCDIR)/web-style.c \
                                $(WEB_SRCDIR)/web-ui.h $(WEB_SRCDIR)/web-pages.h \
                                $(WEB_SRCDIR)/clawt-web.h

# test-web-spend.c #includes the Spend page and what it is drawn with.
$(OUTDIR)/tests/test-web-spend: $(WEB_SRCDIR)/web-spend.c \
                                $(WEB_SRCDIR)/web-app.c $(WEB_SRCDIR)/web-files.c \
                                $(WEB_SRCDIR)/web-ui.c $(WEB_SRCDIR)/web-style.c \
                                $(WEB_SRCDIR)/web-ui.h $(WEB_SRCDIR)/web-pages.h \
                                $(WEB_SRCDIR)/clawt-web.h

# test-web-board.c #includes the board page and what it is drawn with.
$(OUTDIR)/tests/test-web-board: $(WEB_SRCDIR)/web-board.c \
                                $(WEB_SRCDIR)/web-app.c $(WEB_SRCDIR)/web-files.c \
                                $(WEB_SRCDIR)/web-ui.c $(WEB_SRCDIR)/web-style.c \
                                $(WEB_SRCDIR)/web-ui.h $(WEB_SRCDIR)/web-pages.h \
                                $(WEB_SRCDIR)/clawt-web.h

$(OUTDIR)/tests/test-web-render: $(WEB_SRCDIR)/web-ui.c \
                                 $(WEB_SRCDIR)/web-guard.c \
                                 $(WEB_SRCDIR)/web-guard.h \
                                 $(WEB_SRCDIR)/web-navigation.c \
                                 $(WEB_SRCDIR)/web-style.c \
                                 $(WEB_SRCDIR)/web-ui.h \
                                 $(WEB_SRCDIR)/web-pages.h \
                                 $(WEB_SRCDIR)/clawt-web.h

.PHONY: daemon  ## Build clawtillad only
.PHONY: cli  ## Build the clawtilla CLI only
.PHONY: gtk  ## Build clawtilla-gtk only (skipped, loudly, without libadwaita)
.PHONY: web  ## Build the clawtilla-web htmx client only
.PHONY: office  ## Build clawtilla-office, the drawn office (OFFICE=1, on libregnum at LRG_DIR)
.PHONY: lrg  ## Build clawtilla-lrg, the libregnum client (LRG_BACKEND=1, LRG_DIR=../libregnum)
.PHONY: lrg-lib  ## Rebuild LRG_DIR's libregnum archive when missing or stale
.PHONY: lrg-check  ## Syntax-check one lrg client file: make LRG_BACKEND=1 lrg-check F=<file>
.PHONY: lrg-yaml-check  ## Refuse an LRG build whose yaml-glib would not match clawtilla's
daemon: $(DAEMON_BIN_TARGET)
cli:    $(CLI_BIN_TARGET)
web:    $(WEB_BIN_TARGET)

.PHONY: mcp-server  ## Build clawtilla-mcp-server only (an agent's CLI starts this)
mcp-server: $(MCP_BIN_TARGET)

# clawtilla-relay runs inside a gated agent's bubblewrap box and bridges
# loopback ports there to the daemon's egress gate and broker.  It links
# GIO and nothing of clawtilla's, so the box has as little to contain as
# possible.  Named here rather than in config.mk beside the other
# binaries only to keep the version file to the version.
RELAY_SRCDIR     = clients/relay
RELAY_SOURCES    = $(wildcard $(RELAY_SRCDIR)/*.c)
RELAY_BIN_NAME   = clawtilla-relay
RELAY_BIN_TARGET = $(OUTDIR)/$(RELAY_BIN_NAME)

.PHONY: relay  ## Build clawtilla-relay only (the in-box end of a gated network)
relay: $(RELAY_BIN_TARGET)

$(RELAY_BIN_TARGET): $(RELAY_SOURCES) | $(OUTDIR)
	@echo "Building $(RELAY_BIN_NAME)..."
	$(CC) $(CFLAGS) $(RELAY_SOURCES) -o $@ \
		$(shell pkg-config --libs gio-unix-2.0)

# clawtilla-reader is the `clawtilla` a container is given with
# computer.agent_socket: read.  libc and nothing else, because it runs in
# an image clawtilla has never seen (docs/computers.org).
READER_SRCDIR     = clients/reader
READER_SOURCES    = $(wildcard $(READER_SRCDIR)/*.c)
READER_BIN_NAME   = clawtilla-reader
READER_BIN_TARGET = $(OUTDIR)/$(READER_BIN_NAME)

.PHONY: reader  ## Build clawtilla-reader only (what a container asks the daemon with)
reader: $(READER_BIN_TARGET)

$(READER_BIN_TARGET): $(READER_SOURCES) | $(OUTDIR)
	@echo "Building $(READER_BIN_NAME)..."
	$(CC) $(filter-out -fsanitize=%,$(CFLAGS)) $(READER_SOURCES) -o $@

# clawtilla-call is one call's voice: the daemon starts one for each call
# and hands it two sockets (docs/calls.org).
CALL_SRCDIR     = clients/call
CALL_SOURCES    = $(wildcard $(CALL_SRCDIR)/*.c)
CALL_BIN_NAME   = clawtilla-call
CALL_BIN_TARGET = $(OUTDIR)/$(CALL_BIN_NAME)

.PHONY: call-helper  ## Build clawtilla-call only (hears and speaks for an agent on a call)
call-helper: $(CALL_BIN_TARGET)

$(CALL_BIN_TARGET): $(CALL_SOURCES) $(LIB_STATIC) | $(OUTDIR) $(OUTDIR)/clawt-version.h
	@echo "Building $(CALL_BIN_NAME)..."
	$(CC) $(CFLAGS) $(CALL_SOURCES) -o $@ $(LIB_STATIC) $(LDFLAGS)

# CLAWT_BINDIR is baked in so the .mcp.json clawtilla writes for an agent
# names the binary this build installs, rather than whatever else is on
# PATH when the agent starts.
$(MCP_BIN_TARGET): $(MCP_SOURCES) $(LIB_STATIC) | $(OUTDIR) $(OUTDIR)/clawt-version.h
	@echo "Building $(MCP_BIN_NAME)..."
	$(CC) $(CFLAGS) -DCLAWT_BINDIR='"$(BINDIR)"' $(MCP_SOURCES) -o $@ \
		$(LIB_STATIC) $(LDFLAGS)

$(DAEMON_BIN_TARGET): $(DAEMON_SOURCES) $(LIB_STATIC) | $(OUTDIR) $(OUTDIR)/clawt-version.h
	@echo "Building $(DAEMON_BIN_NAME)..."
	$(CC) $(CFLAGS) -I$(DAEMON_SRCDIR) $(DAEMON_SOURCES) -o $@ $(LIB_STATIC) $(LDFLAGS)

# CLAWT_BINDIR is baked in so --generate-systemd-service names the binary
# this build will actually install, rather than whatever else happens to be
# on the system when the unit is written.
$(CLI_BIN_TARGET): $(CLI_SOURCES) $(LIB_STATIC) $(DEFAULT_CONFIG_H) | $(OUTDIR) $(OUTDIR)/clawt-version.h
	@echo "Building $(CLI_BIN_NAME)..."
	$(CC) $(CFLAGS) -I$(CLI_SRCDIR) -DCLAWT_BINDIR='"$(BINDIR)"' \
		$(CLI_SOURCES) -o $@ $(LIB_STATIC) $(LDFLAGS)

$(WEB_BIN_TARGET): $(WEB_SOURCES) $(LIB_STATIC) | $(OUTDIR) $(OUTDIR)/clawt-version.h
	@echo "Building $(WEB_BIN_NAME)..."
	$(CC) $(CFLAGS) -I$(WEB_SRCDIR) -I$(LRG_SRCDIR) $(WEB_SOURCES) -o $@ $(LIB_STATIC) $(LDFLAGS)

# The GTK client is skipped -- loudly, once -- when libadwaita is absent,
# rather than failing the whole build.  Everything else here is headless
# and still useful on a machine with no desktop toolkit installed.
ifeq ($(GTK_AVAILABLE),1)
gtk: $(GTK_BIN_TARGET)

$(GTK_BIN_TARGET): $(GTK_SOURCES) $(LIB_STATIC) | $(OUTDIR) $(OUTDIR)/clawt-version.h
	@echo "Building $(GTK_BIN_NAME)..."
	$(CC) $(CFLAGS) $(GTK_PKG_CFLAGS) -I$(GTK_SRCDIR) $(GTK_SOURCES) \
		-o $@ $(LIB_STATIC) $(GTK_PKG_LIBS) $(LDFLAGS)
else
gtk:
	@echo "Skipping $(GTK_BIN_NAME): $(GTK_PKG_DEPS) not found by pkg-config."
	@echo "  Fedora: layer gtk4-devel and libadwaita-devel into the image."
endif

# ── The libregnum client ──────────────────────────────────────────────
#
# Opt-in (LRG_BACKEND=1), against the libregnum checkout at LRG_DIR.
# `lrg-lib` keeps that checkout's archive current: it is rebuilt when it
# is missing, when any libregnum or graylib source is newer than it, or
# when it lacks a symbol the client links (an archive from before the
# widget set links nothing useful).  The rebuild runs libregnum's own
# `deps' and `lib' with its own defaults and *none* of ours: a
# command-line DEBUG/ASAN/BUILDDIR reaches every nested make through
# MAKEFLAGS, which is how libreclaw's release tree once got built with
# ASan.  The archive is an order-only prerequisite with an empty rule, so
# a fresh archive relinks the client and an untouched one does not.
ifeq ($(LRG_AVAILABLE),1)
lrg: lrg-yaml-check $(LRG_BIN_TARGET)

lrg-lib: | $(OUTDIR)
	@LRG_LIB="$(LRG_LIB)" LRG_DIR="$(LRG_DIR)" LRG_SYMBOLS="$(LRG_REQUIRED_SYMBOLS)" \
		MAKE_CMD="$(MAKE)" tools/clawt-lrg-lib.sh

$(LRG_LIB): | lrg-lib ;

# libregnum's yaml-glib is the one linked (see config.mk), so it must be
# clawtilla's pin or a descendant of it.  A libregnum that pins an older
# or diverged yaml-glib would link, and then misread structures whose
# layout clawtilla's objects were compiled against.
lrg-yaml-check:
	@tools/clawt-lrg-lib.sh --yaml-check "$(LR_YAML_GLIB_DIR)" "$(LRG_YAML_DIR)"

# One file at a time, with the flags the binary uses -- for checking a
# page while the rest of the client is still being written.  A real
# compile to /dev/null rather than -fsyntax-only, which skips the passes
# that report -Wmaybe-uninitialized and -Wunused-function:
#   make LRG_BACKEND=1 lrg-check F=clients/lrg/lrg-chat.c
lrg-check: | $(OUTDIR)/clawt-version.h
	$(CC) $(CFLAGS) $(LRG_CFLAGS) -I$(LRG_SRCDIR) -c -o /dev/null $(F)

$(LRG_BIN_TARGET): $(LRG_SOURCES) $(wildcard $(LRG_SRCDIR)/*.h) $(LIB_STATIC) $(LRG_LIB) | $(OUTDIR) $(OUTDIR)/clawt-version.h
	@echo "Building $(LRG_BIN_NAME)..."
	$(CC) $(CFLAGS) $(LRG_CFLAGS) -I$(LRG_SRCDIR) $(LRG_SOURCES) \
		-o $@ $(LIB_STATIC) $(LRG_LDFLAGS)
# ── The drawn office (OFFICE=1) ──────────────────────────────────────
#
# clawtilla-office: the scene and feed shared with the lrg client, and a
# main.c of its own -- a window, --screenshot, and --embed for the GTK
# client.  Linked exactly as the lrg client is (one yaml-glib).
ifeq ($(OFFICE),1)
office: lrg-yaml-check $(OFFICE_BIN_TARGET)

$(OFFICE_BIN_TARGET): $(wildcard $(OFFICE_SRCDIR)/*.c) $(wildcard $(OFFICE_SRCDIR)/*.h) \
                      $(LIB_STATIC) $(LRG_LIB) | $(OUTDIR) $(OUTDIR)/clawt-version.h
	@echo "Building $(OFFICE_BIN_NAME)..."
	$(CC) $(CFLAGS) $(LRG_CFLAGS) -I$(OFFICE_SRCDIR) $(wildcard $(OFFICE_SRCDIR)/*.c) \
		-o $@ $(LIB_STATIC) $(LRG_LDFLAGS)
else
office:
	@true
endif
else ifeq ($(LRG_BACKEND),1)
office:
	@true
lrg lrg-lib lrg-yaml-check lrg-check:
	@echo "Skipping $(LRG_BIN_NAME): no libregnum at LRG_DIR=$(LRG_DIR)."
	@echo "  Clone libregnum there (with --recursive), or pass LRG_DIR=<path>."
else
office:
	@true
lrg lrg-lib lrg-yaml-check lrg-check:
	@echo "Skipping $(LRG_BIN_NAME): build with LRG_BACKEND=1 (libregnum at LRG_DIR, default ../libregnum)."
endif

# ============================================================
# Plugins
# ============================================================
.PHONY: plugins  ## Build the bundled plugins
plugins: $(LIB_STATIC)
	@mkdir -p $(PLUGIN_OUTDIR)
	@for dir in $(PLUGINS_SRCDIR)/*/; do \
		[ -d "$$dir" ] || continue; \
		name=$$(basename $$dir); \
		srcs=$$(ls $$dir*.c 2>/dev/null); \
		if [ -n "$$srcs" ]; then \
			echo "Building plugin: $$name"; \
			$(CC) $(PLUGIN_CFLAGS) -fPIC $$srcs \
				-o $(PLUGIN_OUTDIR)/libclawt-plugin-$$name.so \
				$(PLUGIN_LDFLAGS) || exit 1; \
		fi; \
	done

# Test fixture plugins.
#
# Built as real .so files rather than mocked, because what the tests are
# actually checking -- the ABI gate, a register function returning the
# wrong GType, an activate() that fails -- only happens through
# g_module_open on a genuine module.
TEST_PLUGIN_SRCDIR = tests/fixtures/plugins
TEST_PLUGIN_OUTDIR = $(OUTDIR)/test-plugins
TEST_PLUGIN_SOURCES = $(wildcard $(TEST_PLUGIN_SRCDIR)/*.c)
TEST_PLUGIN_TARGETS = $(patsubst $(TEST_PLUGIN_SRCDIR)/%.c,\
	$(TEST_PLUGIN_OUTDIR)/libclawt-plugin-%.so,$(TEST_PLUGIN_SOURCES))

.PHONY: test-plugins  ## Build the plugin fixtures the suite loads through g_module_open
test-plugins: $(TEST_PLUGIN_TARGETS)

$(TEST_PLUGIN_OUTDIR)/libclawt-plugin-%.so: $(TEST_PLUGIN_SRCDIR)/%.c \
                                            $(LIB_STATIC)
	@mkdir -p $(TEST_PLUGIN_OUTDIR)
	$(CC) $(PLUGIN_CFLAGS) -fPIC $< -o $@ $(PLUGIN_LDFLAGS)

# ============================================================
# Generated config files and docs tables
#
# src/config/clawt-config-schema.c is the single source of truth for every
# configuration option.  These files are generated from it and checked in,
# so a test can assert they have not drifted.
# ============================================================
$(GENCONFIG_BIN): $(TOOLSDIR)/clawt-genconfig.c $(LIB_STATIC) | $(OUTDIR)
	@echo "Building $(notdir $@)..."
	$(CC) $(CFLAGS) -I$(SRCDIR) $< -o $@ $(LIB_STATIC) $(LDFLAGS)

# ============================================================
# The office world packs clawtilla ships (0.56.0)
#
# Every asset in data/office/worlds is drawn by tools/clawt-office-genworld.c,
# so the packs are CC0 and nothing is downloaded.  The output is committed,
# so only this target needs cairo; a build never does.
# ============================================================
OFFICE_GENWORLD = $(OUTDIR)/clawt-office-genworld

$(OFFICE_GENWORLD): $(TOOLSDIR)/clawt-office-genworld.c | $(OUTDIR)
	@echo "Building $(notdir $@)..."
	$(CC) -std=gnu89 $(WARNINGS) -O2 $< -o $@ \
		$$(pkg-config --cflags --libs cairo json-glib-1.0 glib-2.0) -lm

.PHONY: office-worlds  ## Redraw the shipped office world packs into data/office/worlds
office-worlds: $(OFFICE_GENWORLD)
	@$(OFFICE_GENWORLD) $(DATADIR_SRC)/office/worlds

# The -hd packs: a base pack's layout with art PixelLab and Meshy drew.
# The drawing is done through the services; this assembles the pack from
# HD_WORK/tiles and HD_WORK/models with the daemon's own restyle code.
OFFICE_HDPACK = $(OUTDIR)/clawt-office-hdpack

$(OFFICE_HDPACK): $(TOOLSDIR)/clawt-office-hdpack.c $(LIB_STATIC) | $(OUTDIR)
	@echo "Building $(notdir $@)..."
	$(CC) $(CFLAGS) -I$(SRCDIR) $< -o $@ $(LIB_STATIC) $(LDFLAGS)

.PHONY: office-hdpack  ## Build tools/clawt-office-hdpack (assembles the -hd world packs)
office-hdpack: $(OFFICE_HDPACK)

.PHONY: config-files  ## Regenerate data/{example,default}-config.yaml and the docs tables
config-files: $(GENCONFIG_BIN)
	@echo "Regenerating config files and docs tables from the schema..."
	@$(GENCONFIG_BIN) --example > $(DATADIR_SRC)/example-config.yaml
	@$(GENCONFIG_BIN) --default > $(DATADIR_SRC)/default-config.yaml
	@$(GENCONFIG_BIN) --org     > $(DOCSDIR)/configuration-options.org
	@rm -rf $(DATADIR_SRC)/skills/clawtilla/references/config
	@$(GENCONFIG_BIN) --skill $(DATADIR_SRC)/skills/clawtilla/references
	@echo "  $(DATADIR_SRC)/example-config.yaml"
	@echo "  $(DATADIR_SRC)/default-config.yaml"
	@echo "  $(DOCSDIR)/configuration-options.org"
	@echo "  $(DATADIR_SRC)/skills/clawtilla/references/config-keys.md (+ config/*.md)"

.PHONY: docs-check  ## Fail on undocumented public API or stale doc references
.PHONY: adw-row-cast  ## Fail on a libadwaita row cast that does nothing
.PHONY: gtk-markup  ## Fail on GTK text that would be read as markup
.PHONY: gtk-selection  ## Fail on a GTK handler that reads the selection after a wait
.PHONY: parity  ## Fail when the GTK and web clients have drifted apart
.PHONY: web-smoke  ## Ask a running clawtilla-web for every page it serves

#
# Ask a *running* clawtilla-web for every page it serves.
#
# Not part of `make test`, which is hermetic: this needs a daemon and a
# web client up. It exists because the unit tests cannot see routing --
# a route registered after "/a/:id/:view" is unreachable, and an
# unrecognised view falls back to chat, so a swallowed route renders the
# chat page and answers 200.
#
web-smoke:
	@WEB_SMOKE_URL='$(WEB_SMOKE_URL)' WEB_SMOKE_AGENT='$(WEB_SMOKE_AGENT)' \
		bash $(TOOLSDIR)/clawt-web-smoke.sh

#
# The two graphical clients answer for the same daemon, so they should
# reach the same parts of it. Two clients drifting apart is invisible
# until somebody reaches for the half that was not built, which is
# exactly the kind of thing a check is better at than a habit.
#
parity:
	@bash $(TOOLSDIR)/clawt-client-parity.sh

#
# ADW_ACTION_ROW() is a runtime cast, so an AdwEntryRow or an
# AdwExpanderRow passed through it compiles, logs two criticals and sets
# nothing.  Twenty-two of those had accumulated -- every explanatory
# subtitle in three editors and both urgency badges on the Decisions
# page -- and none of it is visible in a build.
#
adw-row-cast:
	@bash $(TOOLSDIR)/clawt-adw-row-cast.sh

#
# Rows, groups, banners and status pages read their text as markup, so a
# message holding "<" or "&" draws an empty row and nothing says why.
#
gtk-markup:
	@bash $(TOOLSDIR)/clawt-gtk-markup.sh

#
# The agent, room or session on screen, read once the main loop has run
# inside a request: the handler then acts on whatever was chosen meanwhile.
# tests/test-gtk-selection.sh shows it failing (VENTURE #1035).
#
gtk-selection:
	@bash $(TOOLSDIR)/clawt-gtk-selection.sh

# The VENTURE answers the task mirror reads, as VENTURE records them
# (its tests/fixtures/api-contract/) against our copy in
# tests/fixtures/venture/.  Optional: needs a VENTURE checkout beside
# this one, or VENTURE_DIR.  A difference means one side changed the
# contract -- copy theirs over ours once the mirror reads it.
VENTURE_DIR ?= ../venture
check-venture-contract:
	@if [ ! -d "$(VENTURE_DIR)/tests/fixtures/api-contract" ]; then \
		echo "check-venture-contract: no $(VENTURE_DIR)/tests/fixtures/api-contract; set VENTURE_DIR"; \
		exit 1; \
	fi
	@diff -ru "$(VENTURE_DIR)/tests/fixtures/api-contract" \
		"$(TESTDIR)/fixtures/venture" \
		&& echo "check-venture-contract: OK, the same as $(VENTURE_DIR)"

docs-check: $(GENCONFIG_BIN)
	@LIBRECLAW_DEFAULTS="$(LIBRECLAW_DIR)/data/default-config.yaml" \
		sh $(TOOLSDIR)/clawt-docs-check.sh
	@bash $(TOOLSDIR)/clawt-client-parity.sh
	@bash $(TOOLSDIR)/clawt-adw-row-cast.sh
	@bash $(TOOLSDIR)/clawt-gtk-markup.sh
	@bash $(TOOLSDIR)/clawt-gtk-selection.sh

# ============================================================
# pkg-config
# ============================================================
# config.mk is a prerequisite, not just the template -- the same rule the
# generated version header already follows, and for the same reason:
# PREFIX, LIBDIR, INCLUDEDIR and VERSION all live there, so editing one
# has to reach the file that reports them.
#
# That is not the whole of it, because PREFIX is `?=` and usually arrives
# on the *command line*, which changes no file at all.  A .pc generated
# once at the default prefix therefore stays newer than both
# prerequisites for ever, and `make install PREFIX=/somewhere` installs a
# file naming /usr/local -- so `pkg-config --cflags` points a consumer at
# a directory nothing was written to, and the compile fails on a missing
# header with nothing to say the prefix was the reason.  Reproduced
# exactly that way against a staged install, which is why `install`
# regenerates it below rather than trusting the timestamp.
$(PROJECT_NAME)-1.0.pc: $(PROJECT_NAME)-1.0.pc.in config.mk
	@echo "Generating pkg-config file..."
	@sed -e 's|@PREFIX@|$(PREFIX)|g' \
	     -e 's|@LIBDIR@|$(LIBDIR)|g' \
	     -e 's|@INCLUDEDIR@|$(INCLUDEDIR)|g' \
	     -e 's|@VERSION@|$(VERSION)|g' \
	     -e 's|@PLUGIN_DIR@|$(PLUGIN_SYSTEM_DIR)|g' \
	     -e 's|@POD_MODULE_DIR@|$(POD_MODULE_SYSTEM_DIR)|g' \
	     -e 's|@PLUGIN_LDFLAGS@|$(PLUGIN_LDFLAGS)|g' \
	     $< > $@

# Force a regeneration.  The prefix a .pc names is only settled by the
# command line that installs it, and no prerequisite can see that.
.PHONY: pkgconfig  ## Regenerate clawtilla-1.0.pc at the current PREFIX
pkgconfig:
	@rm -f $(PROJECT_NAME)-1.0.pc
	@$(MAKE) --no-print-directory $(PROJECT_NAME)-1.0.pc

# ============================================================
# GObject Introspection
# ============================================================
.PHONY: gir  ## Build Clawt-1.0.gir and .typelib (auto-skipped without g-ir-scanner)
ifeq ($(GIR),1)
gir: $(TYPELIB_FILE)

$(GIR_FILE): $(LIB_SHARED) $(PUBLIC_HEADERS) | $(OUTDIR)
	@echo "Generating GIR file..."
	@# Only -I and --pkg flags go to the scanner.  Handing it $(CFLAGS)
	@# instead looks harmless and is not: it parses -std=gnu89 as its own
	@# -s option and dies with "no such option: -s", which names nothing
	@# that appears anywhere in this rule.  LIBRECLAW_CFLAGS is safe here
	@# precisely because it is nothing but include paths.
	@#
	@# --warn-error because --warn-all on its own only prints.  Four
	@# scanner warnings accumulated behind it -- a doc line beginning
	@# "type:" read as an annotation, two signal blocks missing the
	@# instance argument, and two records with no stated way to copy or
	@# free them -- none of which failed anything, in headers nobody had
	@# reason to reopen.  A warning nothing acts on is a warning that
	@# grows.
	$(GIR_SAN_PRELOAD) $(GIR_SCANNER) \
		--namespace=$(GIR_NAMESPACE) \
		--nsversion=$(GIR_VERSION) \
		--identifier-prefix=Clawt \
		--symbol-prefix=clawt \
		--library=clawt-1.0 \
		--library-path=$(OUTDIR) \
		--include=GLib-2.0 \
		--include=GObject-2.0 \
		--include=Gio-2.0 \
		--include=Json-1.0 \
		--include-uninstalled=$(LIBRECLAW_OUTDIR)/Lc-1.0.gir \
		--add-include-path=$(LIBRECLAW_OUTDIR) \
		--pkg glib-2.0 --pkg gobject-2.0 --pkg gio-2.0 \
		--pkg json-glib-1.0 --pkg libsoup-3.0 \
		-I$(SRCDIR) -I$(OUTDIR) \
		$(LIBRECLAW_CFLAGS) \
		-DCLAWT_COMPILATION \
		--warn-all --warn-error \
		--output=$@ \
		$(PUBLIC_HEADERS) $(LIB_SOURCES)

# --includedir points at libreclaw's build tree, which is where Lc-1.0.gir
# is.  The scanner is told about it too; the compiler has to be told
# separately, and without it the typelib step fails on a .gir the scanner
# was perfectly happy with.
$(TYPELIB_FILE): $(GIR_FILE)
	@if [ -f $< ]; then \
		echo "Generating typelib..."; \
		$(GIR_COMPILER) --includedir=$(LIBRECLAW_OUTDIR) \
			--output=$@ $<; \
	fi
else
gir:
ifdef GIR_AUTO_DISABLED
	@echo "Skipping GObject Introspection: $(GIR_SCANNER) not found (GIR=1 to force)."
endif
ifdef GIR_SAN_DISABLED
	@echo "Skipping GObject Introspection: sanitizer build (GIR=1 to force)."
endif
endif

# ============================================================
# Tests
# ============================================================
#
# Builds the suite without running it.
#
# CLAUDE.md has told people to run `make clean tests` for as long as the
# zero-warning rule has existed, and there was no such target -- make
# answered "Nothing to be done for 'tests'" and exited 0, so a documented
# check for warnings compiled nothing and passed.  Found while chasing a
# test that would not pick up an edit.
#
.PHONY: tests  ## Build the test suite without running it -- the zero-warning check
tests: $(TEST_BINARIES) test-plugins plugins

# The sandbox probe is not a test: test-sandbox-probe runs it inside a real
# bubblewrap box.  It links GLib and nothing of ours, because everything it
# loads has to be in the box -- /usr is, the build tree is not -- and it
# is built without the sanitizers for the same reason: an ASAN runtime
# that wants /proc/self/maps and a ptrace of its own threads is one more
# thing that can fail inside a box for a reason that is not the box.
SANDBOX_PROBE = $(OUTDIR)/tests/clawt-sandbox-probe

$(SANDBOX_PROBE): $(TESTDIR)/clawt-sandbox-probe.c $(BUILD_FLAGS_STAMP) | $(OUTDIR)/tests
	$(CC) $(CSTD) $(WARNINGS) $(CFLAGS_OPT) \
		$(shell pkg-config --cflags glib-2.0) $< -o $@ \
		$(shell pkg-config --libs glib-2.0)

$(OUTDIR)/tests/test-sandbox-probe: $(SANDBOX_PROBE)

# Backup tests exercise the offline CLI dispatcher as well as the library.
$(OUTDIR)/tests/test-backup: $(CLI_BIN_TARGET)
# The offline validator test exercises argument parsing in the real CLI.
$(OUTDIR)/tests/test-config-offline: $(CLI_BIN_TARGET)
# The call connection test starts the real clawtilla-call.
$(OUTDIR)/tests/test-call-connect: $(CALL_BIN_TARGET) $(OUTDIR)/tests/libfake-sherpa.so
# With ai-glib's stand-in for sherpa-onnx, whose voice can be held.
#
# $(LDFLAGS) names the libreclaw archives.  Without a prerequisite that
# builds them, a parallel `make test` in a fresh checkout links this
# first and ld cannot find the archives.  Order-only, so a newer archive
# does not by itself relink the module.  The bundled plugins and the
# test-plugin fixtures link $(PLUGIN_LDFLAGS) (pkg-config libs only) and
# already depend on $(LIB_STATIC), which depends on $(LIBRECLAW_STATIC).
FAKE_SHERPA_DIR = deps/libreclaw/deps/ai-glib
$(OUTDIR)/tests/libfake-sherpa.so: $(FAKE_SHERPA_DIR)/tests/fake-sherpa.c \
		$(FAKE_SHERPA_DIR)/deps/sherpa-onnx-c-api/c-api.h \
		| $(OUTDIR)/tests $(LIBRECLAW_STATIC)
	$(CC) $(filter-out -fsanitize=%,$(CFLAGS)) -I$(FAKE_SHERPA_DIR) -shared \
		-o $@ $< $(LDFLAGS)
# And this one the CLI, which asks the daemon to start it too.
$(OUTDIR)/tests/test-call-cli: $(CLI_BIN_TARGET) $(CALL_BIN_TARGET)
# The agent socket test asks with the CLI and with a container's client.
$(OUTDIR)/tests/test-agent-socket: $(CLI_BIN_TARGET) $(READER_BIN_TARGET)
# The sentinel test runs the real CLI as the daemon's child.
$(OUTDIR)/tests/test-sentinel: $(CLI_BIN_TARGET)
# The policy hook test runs the real CLI's policy-hook against a fake daemon.
$(OUTDIR)/tests/test-policy-hook: $(CLI_BIN_TARGET)
# So does the approval test, with the CLI's connector relay as well.
$(OUTDIR)/tests/test-approval-shows-call: $(CLI_BIN_TARGET)
# The notify test reads the unit the real CLI generates.
$(OUTDIR)/tests/test-daemon-notify: $(CLI_BIN_TARGET)
# routine set --when runs the real CLI against a fake daemon.
$(OUTDIR)/tests/test-routine-set-when: $(CLI_BIN_TARGET)
# grok setup --routine-key - runs the real CLI against the test's daemon.
$(OUTDIR)/tests/test-grok: $(CLI_BIN_TARGET)
# The MCP server test runs the real server against a stand-in daemon.
$(OUTDIR)/tests/test-mcp-server: $(MCP_BIN_TARGET)

# Each binary runs on its own, TEST_JOBS at a time (default: one per
# core), with its own log under $(OUTDIR)/test-logs/ and its own private
# TMPDIR; the run ends with a summary naming every binary that did not
# pass and its log.  A test file marked `clawt-test: serial` runs alone
# afterwards, because it asserts a wall-clock bound a loaded machine
# would break.  Litter and the floor are checked as before -- see
# tools/clawt-test-run.sh (VENTURE #426).
TEST_JOBS ?=
TEST_TIMEOUT ?= 1800

.PHONY: test-deps-check  ## Check what the suite needs and a build does not (GStreamer elements)
test-deps-check:
	@bash $(TOOLSDIR)/clawt-test-deps-check.sh

.PHONY: test  ## Build and run the hermetic test suite (TEST_JOBS=N binaries at once)
test: test-deps-check $(TEST_BINARIES) test-plugins plugins $(DAEMON_BIN_TARGET)
	@LSAN_OPTIONS="suppressions=$(CURDIR)/$(TESTDIR)/lsan-upstream.supp:print_suppressions=0" \
		bash $(TOOLSDIR)/clawt-test-run.sh -j "$(TEST_JOBS)" \
			-t "$(TEST_TIMEOUT)" -b $(OUTDIR) \
			-p $(abspath $(CLAWT_POD_MODULE_DIR)) $(TEST_BINARIES)

# The release gate AGENTS.md ("Versioning") asks for before a tag: the
# five steps in order, each logged under build/gate/, stopping at the
# first that fails or warns, with each step's wall time at the end.
# The script runs its own makes; MAKEFLAGS is dropped so that a
# `make gate DEBUG=1` cannot turn the release half into a debug build.
GATE_JOBS ?=

.PHONY: gate  ## The release gate: clean builds, both suites, docs-check, parity (fail-fast)
gate:
	@env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL \
		bash $(TOOLSDIR)/clawt-gate.sh -j "$(GATE_JOBS)"

.PHONY: test-verbose  ## Same as test, with each binary's own output
test-verbose: $(TEST_BINARIES) test-plugins plugins
	@for t in $(TEST_BINARIES); do \
		[ -x "$$t" ] || continue; \
		echo "=== $$(basename $$t) ==="; \
		"$$t" --verbose || exit 1; \
	done

# Tests that need real podman / libvirt / gowl / gsurf.  Kept out of
# `make test` so the default suite stays hermetic and runs anywhere.  The
# shell tests run here too: test-browser-integration.sh is one of them.
.PHONY: test-integration  ## Run the tests needing podman/libvirt/gowl (CLAWT_TEST_INTEGRATION=1)
test-integration: $(TEST_BINARIES) matrix-peer
	@echo "Running integration tests (CLAWT_TEST_INTEGRATION=1)..."
	@fail=0; \
	for t in $(TEST_BINARIES); do \
		[ -x "$$t" ] || continue; \
		CLAWT_TEST_INTEGRATION=1 "$$t" || fail=1; \
	done; \
	for s in $(wildcard $(TESTDIR)/test-*.sh); do \
		echo "  --> $$(basename $$s)"; \
		CLAWT_TEST_INTEGRATION=1 CLAWT_BUILD_DIR=$(OUTDIR) sh "$$s" || fail=1; \
	done; \
	[ $$fail -eq 0 ] || { echo "INTEGRATION TESTS FAILED"; exit 1; }; \
	echo "All integration tests passed."

# ============================================================
# Install / uninstall
# ============================================================
.PHONY: install  ## Install library, headers, binaries, plugins, pod modules and data
install: all
	@echo "Installing to $(DESTDIR)$(PREFIX)..."
	@# Before anything else: PREFIX usually arrives on the command line,
	@# so the .pc sitting in the tree may name whatever prefix the last
	@# build used.  Installing that one hands every consumer an
	@# includedir nothing was written to.
	@$(MAKE) --no-print-directory pkgconfig
	install -d $(DESTDIR)$(LIBDIR)
	install -d $(DESTDIR)$(BINDIR)
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0
	install -d $(DESTDIR)$(PKGCONFIGDIR)
	install -d $(DESTDIR)$(PLUGIN_SYSTEM_DIR)
	install -d $(DESTDIR)$(POD_MODULE_SYSTEM_DIR)
	install -d $(DESTDIR)$(DATADIR)/$(PROJECT_NAME)
	install -m 755 $(LIB_SHARED) $(DESTDIR)$(LIBDIR)/
	ln -sf $(notdir $(LIB_SHARED)) $(DESTDIR)$(LIBDIR)/$(LIB_SONAME)
	ln -sf $(LIB_SONAME) $(DESTDIR)$(LIBDIR)/$(LIB_NAME).so
	install -m 644 $(LIB_STATIC) $(DESTDIR)$(LIBDIR)/
	install -m 755 $(DAEMON_BIN_TARGET) $(DESTDIR)$(BINDIR)/
	install -m 755 $(CLI_BIN_TARGET) $(DESTDIR)$(BINDIR)/
	install -m 755 $(MCP_BIN_TARGET) $(DESTDIR)$(BINDIR)/
	install -m 755 $(RELAY_BIN_TARGET) $(DESTDIR)$(BINDIR)/
	install -m 755 $(READER_BIN_TARGET) $(DESTDIR)$(BINDIR)/
	install -m 755 $(CALL_BIN_TARGET) $(DESTDIR)$(BINDIR)/
	@[ -x $(GTK_BIN_TARGET) ] && install -m 755 $(GTK_BIN_TARGET) $(DESTDIR)$(BINDIR)/ || true
	@[ -x $(WEB_BIN_TARGET) ] && install -m 755 $(WEB_BIN_TARGET) $(DESTDIR)$(BINDIR)/ || true
	@[ -x $(LRG_BIN_TARGET) ] && install -m 755 $(LRG_BIN_TARGET) $(DESTDIR)$(BINDIR)/ || true
	@[ -x $(OFFICE_BIN_TARGET) ] && install -m 755 $(OFFICE_BIN_TARGET) $(DESTDIR)$(BINDIR)/ || true
	@for h in $(PUBLIC_HEADERS); do \
		sub=$$(dirname $${h#$(SRCDIR)/}); \
		install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/$$sub; \
		install -m 644 $$h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/$$sub/; \
	done
	install -m 644 $(OUTDIR)/clawt-version.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/
	install -m 644 $(PROJECT_NAME)-1.0.pc $(DESTDIR)$(PKGCONFIGDIR)/
	install -m 644 $(DATADIR_SRC)/example-config.yaml $(DESTDIR)$(DATADIR)/$(PROJECT_NAME)/
	install -m 644 $(DATADIR_SRC)/default-config.yaml $(DESTDIR)$(DATADIR)/$(PROJECT_NAME)/
	install -d $(DESTDIR)$(DATADIR)/$(PROJECT_NAME)/connectors.d
	@# clawtilla-web's scripts and its app icons, which it serves from
	@# here once installed (find_static_dir() in clients/web/main.c).
	install -d $(DESTDIR)$(DATADIR)/$(PROJECT_NAME)/web/icons
	install -m 644 $(DATADIR_SRC)/web/*.js $(DESTDIR)$(DATADIR)/$(PROJECT_NAME)/web/
	install -m 644 $(DATADIR_SRC)/web/icons/*.png \
		$(DESTDIR)$(DATADIR)/$(PROJECT_NAME)/web/icons/
	install -m 644 $(DATADIR_SRC)/connectors.d/*.yaml \
		$(DESTDIR)$(DATADIR)/$(PROJECT_NAME)/connectors.d/
	@$(MAKE) --no-print-directory install-office-worlds
	@for p in $(PLUGIN_OUTDIR)/*.so; do \
		[ -f "$$p" ] && install -m 755 "$$p" $(DESTDIR)$(PLUGIN_SYSTEM_DIR)/ || true; \
	done
	@# The container and vm_virtmanager modules are how the computer
	@# backends do their work, so an installed clawtilla needs them too.
	@for m in $(CLAWT_POD_MODULE_DIR)/*.so; do \
		[ -f "$$m" ] && install -m 755 "$$m" $(DESTDIR)$(POD_MODULE_SYSTEM_DIR)/ || true; \
	done
	@# And the program the bacon module runs copies of its shell in, which
	@# it looks for beside itself: without it a command substitution in a
	@# rule's bacon script can hang the daemon (VENTURE #1020).
	@if [ -x "$(CLAWT_POD_MODULE_DIR)/bacon" ]; then \
		install -m 755 "$(CLAWT_POD_MODULE_DIR)/bacon" $(DESTDIR)$(POD_MODULE_SYSTEM_DIR)/; \
	fi
	@if [ -f $(GIR_FILE) ]; then \
		install -d $(DESTDIR)$(DATADIR)/gir-1.0; \
		install -m 644 $(GIR_FILE) $(DESTDIR)$(DATADIR)/gir-1.0/; \
	fi
	@if [ -f $(TYPELIB_FILE) ]; then \
		install -d $(DESTDIR)$(LIBDIR)/girepository-1.0; \
		install -m 644 $(TYPELIB_FILE) $(DESTDIR)$(LIBDIR)/girepository-1.0/; \
	fi
	@echo "Install complete."

# The shipped office world packs (clawt_daemon_office_world_dirs()),
# each copied whole.  The -hd packs keep their models in a models/
# subdirectory, and `install` handed a directory says "omitting
# directory" and fails, which failed every `make install` from 0.78.0
# on.  Its own target so tests/test-install-office-worlds.sh can run it
# without building everything `install` depends on.
OFFICE_WORLDS_SRC := $(DATADIR_SRC)/office/worlds
OFFICE_WORLDS_DST  = $(DESTDIR)$(DATADIR)/$(PROJECT_NAME)/office/worlds

.PHONY: install-office-worlds  ## Install the shipped office world packs, subdirectories included
install-office-worlds:
	@# find is not the last command of its pipe, so its failure would
	@# not fail the recipe: a missing source has to be refused here.
	@test -d $(OFFICE_WORLDS_SRC) || { echo "missing $(OFFICE_WORLDS_SRC)"; exit 1; }
	@install -d "$(OFFICE_WORLDS_DST)"
	@find $(OFFICE_WORLDS_SRC) -mindepth 1 -type d | while IFS= read -r d; do \
		install -d "$(OFFICE_WORLDS_DST)/$${d#$(OFFICE_WORLDS_SRC)/}" || exit 1; \
	done
	@find $(OFFICE_WORLDS_SRC) -mindepth 1 -type f | while IFS= read -r f; do \
		install -m 644 "$$f" "$(OFFICE_WORLDS_DST)/$${f#$(OFFICE_WORLDS_SRC)/}" || exit 1; \
	done

.PHONY: uninstall  ## Remove what install put down
uninstall:
	rm -f $(DESTDIR)$(LIBDIR)/$(LIB_NAME).so*
	rm -f $(DESTDIR)$(LIBDIR)/$(LIB_NAME).a
	rm -f $(DESTDIR)$(BINDIR)/$(DAEMON_BIN_NAME)
	rm -f $(DESTDIR)$(BINDIR)/$(CLI_BIN_NAME)
	rm -f $(DESTDIR)$(BINDIR)/$(MCP_BIN_NAME)
	rm -f $(DESTDIR)$(BINDIR)/$(RELAY_BIN_NAME)
	rm -f $(DESTDIR)$(BINDIR)/$(READER_BIN_NAME)
	rm -f $(DESTDIR)$(BINDIR)/$(CALL_BIN_NAME)
	rm -f $(DESTDIR)$(BINDIR)/$(GTK_BIN_NAME)
	rm -f $(DESTDIR)$(BINDIR)/$(WEB_BIN_NAME)
	rm -f $(DESTDIR)$(BINDIR)/$(LRG_BIN_NAME)
	rm -f $(DESTDIR)$(BINDIR)/$(OFFICE_BIN_NAME)
	rm -rf $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0
	rm -f $(DESTDIR)$(PKGCONFIGDIR)/$(PROJECT_NAME)-1.0.pc
	rm -rf $(DESTDIR)$(LIBDIR)/$(PROJECT_NAME)
	rm -rf $(DESTDIR)$(DATADIR)/$(PROJECT_NAME)
	rm -f $(DESTDIR)$(DATADIR)/gir-1.0/$(GIR_NAMESPACE)-$(GIR_VERSION).gir
	rm -f $(DESTDIR)$(LIBDIR)/girepository-1.0/$(GIR_NAMESPACE)-$(GIR_VERSION).typelib

# The /clawtilla agent skill, for the agents on *this* machine: the
# bundle in data/skills/clawtilla is symlinked into $(AGENTS_HOME)/skills
# (the directory ai-glib's harnesses, Claude Code, codex and the fleet's
# own skills.extra_dirs share), and each agent CLI's skills directory
# links to that.  Symlinks, so an edit or a `make config-files` here is
# what every agent reads next, with nothing to reinstall.  SKILLS_COPY=1
# copies instead, for a machine that will not keep this checkout.  A
# path that exists and is not this skill is left alone and reported.
# The fleet's own agents need none of this: the daemon carries the skill
# as a bundled one (docs/skills.org).
AGENTS_HOME ?= $(HOME)/.agents
CLAUDE_DIR  ?= $(HOME)/.claude
GROK_DIR    ?= $(HOME)/.grok
SKILLS_COPY ?= 0
SKILL_NAME  := clawtilla
SKILL_SRC   := $(CURDIR)/$(DATADIR_SRC)/skills/$(SKILL_NAME)
SKILL_DST   := $(AGENTS_HOME)/skills/$(SKILL_NAME)
SKILL_LINKS := $(CLAUDE_DIR)/skills/$(SKILL_NAME) $(GROK_DIR)/skills/$(SKILL_NAME)

.PHONY: install-skill install-skills  ## Symlink the /clawtilla skill into ~/.agents, ~/.claude and ~/.grok skills
install-skills: install-skill
install-skill:
	@test -f "$(SKILL_SRC)/SKILL.md" || { echo "missing $(SKILL_SRC)/SKILL.md"; exit 1; }
	@mkdir -p "$(AGENTS_HOME)/skills"
	@dst="$(SKILL_DST)"; \
	if [ -L "$$dst" ]; then rm -f "$$dst" || exit 1; \
	elif [ -e "$$dst" ]; then \
		grep -qx "name: $(SKILL_NAME)" "$$dst/SKILL.md" 2>/dev/null || \
			{ echo "$$dst exists and is not the $(SKILL_NAME) skill; leaving it"; exit 1; }; \
		rm -r "$$dst" || exit 1; \
	fi; \
	if [ "$(SKILLS_COPY)" = "1" ]; then cp -R "$(SKILL_SRC)" "$$dst" && chmod -R u+rwX,go+rX "$$dst" || exit 1; \
	else ln -s "$(SKILL_SRC)" "$$dst" || exit 1; fi; \
	echo "  INSTALL $$dst"
	@for link in $(SKILL_LINKS); do \
		mkdir -p "$$(dirname "$$link")"; \
		if [ -L "$$link" ]; then rm -f "$$link"; \
		elif [ -e "$$link" ]; then \
			echo "$$link exists and is not a link to the $(SKILL_NAME) skill; leaving it"; exit 1; \
		fi; \
		ln -s "$(SKILL_DST)" "$$link" && echo "  LINK    $$link -> $(SKILL_DST)" || exit 1; \
	done

.PHONY: uninstall-skill uninstall-skills  ## Remove what install-skill put down
uninstall-skills: uninstall-skill
uninstall-skill:
	@for p in $(SKILL_LINKS) $(SKILL_DST); do \
		if [ -L "$$p" ]; then rm -f "$$p" && echo "  REMOVE  $$p"; \
		elif [ -e "$$p" ] && grep -qx "name: $(SKILL_NAME)" "$$p/SKILL.md" 2>/dev/null; then \
			rm -r "$$p" && echo "  REMOVE  $$p"; fi; \
	done

.PHONY: version  ## Print the version and the git SHA this tree is at
version:
	@echo "$(PROJECT_NAME) $(VERSION) ($(GIT_SHA))"

endif # __MIXED

# Explicit integration target: the hermetic suite must never need a display
# or a running daemon. See docs/ui-usability.org for the isolated fixture.
.PHONY: test-gtk-navigation test-gtk-face test-gtk-roster test-gtk-markup test-gtk-measure test-gtk-matrix-sign-in test-gtk-verify-prompt test-gtk-drafts test-gtk-lifetimes test-gtk-call
ifeq ($(GTK_AVAILABLE),1)
$(OUTDIR)/test-gtk-navigation: tests/integration/test-gtk-navigation.c $(GTK_SOURCES) $(wildcard clients/gtk/*.h) $(LIB_STATIC) | $(OUTDIR) $(OUTDIR)/clawt-version.h
	$(CC) $(CFLAGS) $(GTK_PKG_CFLAGS) -I$(GTK_SRCDIR) $< \
		$(filter-out $(GTK_SRCDIR)/main.c $(GTK_SRCDIR)/gtk-navigation.c,$(GTK_SOURCES)) \
		-o $@ $(LIB_STATIC) $(GTK_PKG_LIBS) $(LDFLAGS)

test-gtk-navigation: $(OUTDIR)/test-gtk-navigation
	$(OUTDIR)/test-gtk-navigation

# The face widget and picker (0.53.0): needs a display, never a daemon.
$(OUTDIR)/test-gtk-face: tests/integration/test-gtk-face.c $(GTK_SOURCES) $(wildcard clients/gtk/*.h) $(LIB_STATIC) | $(OUTDIR) $(OUTDIR)/clawt-version.h
	$(CC) $(CFLAGS) $(GTK_PKG_CFLAGS) -I$(GTK_SRCDIR) $< \
		$(filter-out $(GTK_SRCDIR)/main.c,$(GTK_SOURCES)) \
		-o $@ $(LIB_STATIC) $(GTK_PKG_LIBS) $(LDFLAGS)

test-gtk-face: $(OUTDIR)/test-gtk-face
	$(OUTDIR)/test-gtk-face

# The sidebar's waiting dots (#198 #306): needs a display, never a daemon.
$(OUTDIR)/test-gtk-roster: tests/integration/test-gtk-roster.c $(GTK_SOURCES) $(wildcard clients/gtk/*.h) $(LIB_STATIC) | $(OUTDIR) $(OUTDIR)/clawt-version.h
	$(CC) $(CFLAGS) $(GTK_PKG_CFLAGS) -I$(GTK_SRCDIR) $< \
		$(filter-out $(GTK_SRCDIR)/main.c,$(GTK_SOURCES)) \
		-o $@ $(LIB_STATIC) $(GTK_PKG_LIBS) $(LDFLAGS)

test-gtk-roster: $(OUTDIR)/test-gtk-roster
	$(OUTDIR)/test-gtk-roster

# Decision rows and toasts drawn as text, never markup (VENTURE #476):
# needs a display, never a daemon.
$(OUTDIR)/test-gtk-markup: tests/integration/test-gtk-markup.c $(GTK_SOURCES) $(wildcard clients/gtk/*.h) $(LIB_STATIC) | $(OUTDIR) $(OUTDIR)/clawt-version.h
	$(CC) $(CFLAGS) $(GTK_PKG_CFLAGS) -I$(GTK_SRCDIR) $< \
		$(filter-out $(GTK_SRCDIR)/main.c,$(GTK_SOURCES)) \
		-o $@ $(LIB_STATIC) $(GTK_PKG_LIBS) $(LDFLAGS)

test-gtk-markup: $(OUTDIR)/test-gtk-markup
	$(OUTDIR)/test-gtk-markup

# What was typed into Activity and Decisions survives their rebuilds
# (VENTURE #797): a display, no daemon.
$(OUTDIR)/test-gtk-drafts: tests/integration/test-gtk-drafts.c $(GTK_SOURCES) $(wildcard clients/gtk/*.h) $(LIB_STATIC) | $(OUTDIR) $(OUTDIR)/clawt-version.h
	$(CC) $(CFLAGS) $(GTK_PKG_CFLAGS) -I$(GTK_SRCDIR) $< \
		$(filter-out $(GTK_SRCDIR)/main.c,$(GTK_SOURCES)) \
		-o $@ $(LIB_STATIC) $(GTK_PKG_LIBS) $(LDFLAGS)

test-gtk-drafts: $(OUTDIR)/test-gtk-drafts
	$(OUTDIR)/test-gtk-drafts

# The chat column reflowing in the frame of a resize (#479): a display, no daemon.
$(OUTDIR)/test-gtk-measure: tests/integration/test-gtk-measure.c $(GTK_SOURCES) $(wildcard clients/gtk/*.h) $(LIB_STATIC) | $(OUTDIR) $(OUTDIR)/clawt-version.h
	$(CC) $(CFLAGS) $(GTK_PKG_CFLAGS) -I$(GTK_SRCDIR) $< \
		$(filter-out $(GTK_SRCDIR)/main.c,$(GTK_SOURCES)) \
		-o $@ $(LIB_STATIC) $(GTK_PKG_LIBS) $(LDFLAGS)

test-gtk-measure: $(OUTDIR)/test-gtk-measure
	$(OUTDIR)/test-gtk-measure

# Closing the editor while a Matrix sign-in waits (#628): a display and
# ASAN=1; the test runs its own fake daemon.  Leak detection is off for
# this one binary: GTK's process-lifetime caches are not what it tests,
# a use-after-free is, and ASan reports that regardless.
$(OUTDIR)/test-gtk-matrix-sign-in: tests/integration/test-gtk-matrix-sign-in.c tests/integration/clawt-gtk-fake.h $(GTK_SOURCES) $(wildcard clients/gtk/*.h) $(LIB_STATIC) | $(OUTDIR) $(OUTDIR)/clawt-version.h
	$(CC) $(CFLAGS) $(GTK_PKG_CFLAGS) -I$(GTK_SRCDIR) -Itests $< \
		$(filter-out $(GTK_SRCDIR)/main.c $(GTK_SRCDIR)/gtk-prefs-integrations.c,$(GTK_SOURCES)) \
		-o $@ $(LIB_STATIC) $(GTK_PKG_LIBS) $(LDFLAGS)

test-gtk-matrix-sign-in: $(OUTDIR)/test-gtk-matrix-sign-in
	ASAN_OPTIONS=detect_leaks=0 $(OUTDIR)/test-gtk-matrix-sign-in

# The Matrix verification dialog (#716): a display; its own fake daemon.
$(OUTDIR)/test-gtk-verify-prompt: tests/integration/test-gtk-verify-prompt.c tests/integration/clawt-gtk-fake.h $(GTK_SOURCES) $(wildcard clients/gtk/*.h) $(LIB_STATIC) | $(OUTDIR) $(OUTDIR)/clawt-version.h
	$(CC) $(CFLAGS) $(GTK_PKG_CFLAGS) -I$(GTK_SRCDIR) -Itests $< \
		$(filter-out $(GTK_SRCDIR)/main.c $(GTK_SRCDIR)/gtk-verify-prompt.c,$(GTK_SOURCES)) \
		-o $@ $(LIB_STATIC) $(GTK_PKG_LIBS) $(LDFLAGS)

test-gtk-verify-prompt: $(OUTDIR)/test-gtk-verify-prompt
	ASAN_OPTIONS=detect_leaks=0 $(OUTDIR)/test-gtk-verify-prompt

# What a person does while a window waits for the daemon (#998 #1001
# #1002): a display and ASAN=1; its own fake daemons.
GTK_LIFETIMES_INCLUDES := main.c clawt-window.c gtk-chat.c gtk-prefs-federation.c gtk-point.c
$(OUTDIR)/test-gtk-lifetimes: tests/integration/test-gtk-lifetimes.c tests/integration/clawt-gtk-fake.h $(GTK_SOURCES) $(wildcard clients/gtk/*.h) $(LIB_STATIC) | $(OUTDIR) $(OUTDIR)/clawt-version.h
	$(CC) $(CFLAGS) $(GTK_PKG_CFLAGS) -I$(GTK_SRCDIR) -Itests $< \
		$(filter-out $(addprefix $(GTK_SRCDIR)/,$(GTK_LIFETIMES_INCLUDES)),$(GTK_SOURCES)) \
		-o $@ $(LIB_STATIC) $(GTK_PKG_LIBS) $(LDFLAGS)

test-gtk-lifetimes: $(OUTDIR)/test-gtk-lifetimes
	ASAN_OPTIONS=detect_leaks=0 $(OUTDIR)/test-gtk-lifetimes

# Talking to an agent from the window (#1049): a display; its own daemon in
# this process, and test sources for microphone, speaker and camera.
$(OUTDIR)/test-gtk-call: tests/integration/test-gtk-call.c tests/clawt-test-call-daemon.h tests/clawt-test-call.h $(GTK_SOURCES) $(wildcard clients/gtk/*.h) $(LIB_STATIC) | $(OUTDIR) $(OUTDIR)/clawt-version.h
	$(CC) $(CFLAGS) $(GTK_PKG_CFLAGS) -I$(GTK_SRCDIR) -Itests $< \
		$(filter-out $(GTK_SRCDIR)/main.c $(GTK_SRCDIR)/gtk-call.c,$(GTK_SOURCES)) \
		-o $@ $(LIB_STATIC) $(GTK_PKG_LIBS) $(LDFLAGS)

test-gtk-call: $(OUTDIR)/test-gtk-call
	ASAN_OPTIONS=detect_leaks=0 $(OUTDIR)/test-gtk-call
else
test-gtk-call:
	@echo 'The GTK call test requires gtk4-devel and libadwaita-devel.' >&2
	@exit 1
test-gtk-navigation:
	@echo 'GTK navigation test requires gtk4-devel and libadwaita-devel.' >&2
	@exit 1
test-gtk-face:
	@echo 'GTK face test requires gtk4-devel and libadwaita-devel.' >&2
	@exit 1
test-gtk-roster:
	@echo 'GTK roster test requires gtk4-devel and libadwaita-devel.' >&2
	@exit 1
test-gtk-markup:
	@echo 'GTK markup test requires gtk4-devel and libadwaita-devel.' >&2
	@exit 1
test-gtk-measure:
	@echo 'GTK measure test requires gtk4-devel and libadwaita-devel.' >&2
	@exit 1
endif

endif # install-deps on its own
