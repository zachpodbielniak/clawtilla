# CLAUDE.md - clawtilla

## Build and Test Commands

```bash
# Release build
make

# Debug build
make DEBUG=1

# Clean current build type (leaves deps/libreclaw built -- it is slow)
make clean
make DEBUG=1 clean

# Clean every vendored dep, recursively, in both build types
make clean-deps

# The above plus clawtilla's own output: the next `make all` rebuilds
# everything from nothing (about two minutes)
make clean-all

# Run the hermetic test suite: every binary side by side (TEST_JOBS=N),
# one log each in build/<type>/test-logs/, a summary naming what failed
make test
make DEBUG=1 test
make test-verbose

# The release gate (see Versioning): both clean builds, both suites,
# docs-check and parity, in order, stopping at the first failure
make gate

# Tests that need real podman / libvirt / gowl
make test-integration

# Regenerate the config files and docs tables from the schema
make config-files

# Fail on undocumented public API or stale doc references
make docs-check

# The optional libregnum client, against ../libregnum (or LRG_DIR=...)
make LRG_BACKEND=1
make LRG_BACKEND=1 test
make LRG_BACKEND=1 lrg-check F=clients/lrg/lrg-chat.c

# The drawn office: clawtilla-office and the lrg Office view, on
# libregnum >= 0.11.1 at LRG_DIR (OFFICE=1 implies LRG_BACKEND=1)
make OFFICE=1
make OFFICE=1 test

# Full rebuild
make clean all
make DEBUG=1 ASAN=1 clean all

# The /clawtilla agent skill (data/skills/clawtilla): symlink it into
# ~/.agents/skills, ~/.claude/skills and ~/.grok/skills (SKILLS_COPY=1 copies)
make install-skill
make uninstall-skill
```

## Build Environment

Builds on the bare host. Every dependency is layered into the Hyacinth Macaw
image, so no container is needed.

`deps/libreclaw` is the only submodule, and it brings its own six
(ai-glib, yaml-glib, podomation, mcp-glib, htmx-glib, and matrix-glib with
orm-glib and vodozemac under it). A default build compiles all six
(`MATRIX_GLIB=1` is the default since 0.94.0, VENTURE #717);
`make MATRIX_GLIB=0` leaves matrix-glib out. Check them all out with:

```bash
git submodule update --init --recursive
```

Required Fedora packages. The first block is what libreclaw already needs;
the second is what clawtilla adds:

| pkg-config / command | Fedora package | Needed for |
|---|---|---|
| `glib-2.0`, `gobject-2.0`, `gio-2.0`, `gio-unix-2.0`, `gmodule-2.0` | `glib2-devel` | everything |
| `libsoup-3.0` | `libsoup3-devel` | HTTP, WebSocket |
| `json-glib-1.0` | `json-glib-devel` | wire protocol |
| `libcmark` | `cmark-devel` | markdown rendering |
| `sqlite3` | `sqlite-devel` | mailbox store |
| `libetpan` | `libetpan-devel` | libreclaw's email channel |
| `libpq` | `libpq-devel` | libreclaw's postgres backend |
| `libdex-1` | `libdex-devel` | async futures |
| `yaml-0.1` | `libyaml-devel` | yaml-glib |
| `libxml-2.0` | `libxml2-devel` | ai-glib's HTML-parsing search tools |
| `gstreamer-1.0`, `gstreamer-app-1.0` | `gstreamer1-devel`, `gstreamer1-plugins-base-devel` | ai-glib's voice sessions |
| `gudev-1.0` | `libgudev-devel` | podomation |
| `nettle`, `hogweed` | `nettle-devel` | federation: Ed25519 fleet keys, X25519 sealing |
| `gtk4` | `gtk4-devel` | GTK client |
| `libadwaita-1` | `libadwaita-devel` | GTK client |
| `libqrencode` | `qrencode-devel` (`qrencode-libs` at runtime) | pairing QR codes (optional; detected, `QRENCODE=0` to skip) |
| `libpipewire-0.3` | `pipewire-devel` (`pipewire-libs` at runtime) | Point and Chat's portal capture: a screen frame and the pointer (optional; detected, `PIPEWIRE=0` to skip) |
| GStreamer `pngenc`, `pngdec` | `gstreamer1-plugins-good` | Point and Chat's crop and thumbnail; a call's microphone and speaker (runtime) |
| GStreamer `webrtcdsp`, `webrtcbin` | `gstreamer1-plugins-bad-free` | the echo canceller on a call (runtime; `call --echo` does without), and calls over Matrix |
| GStreamer `nicesrc` | `libnice-gstreamer1` | calls over Matrix (runtime) |
| `gstreamer-webrtc-1.0`, `-rtp-1.0`, `-sdp-1.0` | `gstreamer1-plugins-bad-free-devel`, `gstreamer1-plugins-base-devel` | `MATRIX_GLIB=1` (default; `=0` skips): calls over Matrix, in the libreclaw executable only |
| `libonnxruntime`, `cmake`, `gcc-c++` | `onnxruntime-devel`, `cmake`, `gcc-c++` | only to build sherpa-onnx for local speech (ai-glib's `tools/build-sherpa.sh`); `onnxruntime` and `espeak-ng` to run it |
| `libvirt` | `libvirt-devel` | podomation's vm_virtmanager module |
| `cargo`, `rustc` | `rust`, `cargo` | `MATRIX_GLIB=1` (default; `=0` skips): matrix-glib's vodozemac shim (Rust) |
| `sqlcipher` | `sqlcipher-devel` (`sqlcipher` at runtime) | `MATRIX_GLIB=1` (default; `=0` skips): the encrypted Matrix store, in the libreclaw executable only |
| `libsecret-1` | `libsecret-devel` | `MATRIX_GLIB=1` (default; `=0` skips): matrix-glib links its desktop secret store |
| `libcrypto` | `openssl-devel` | `MATRIX_GLIB=1` (default; `=0` skips): matrix-glib's and libreclaw's crypto |
| `virsh`, `libvirtd` | `libvirt-daemon-kvm`, `libvirt-client` | VM computers (runtime) |
| `qemu-system-x86_64` | `qemu-system-x86-core` | VM computers, on an x86_64 host only (runtime) |
| `qemu-img` | `qemu-img` | VM disk creation (runtime) |
| `virtiofsd` | `virtiofsd` | mount paths into VMs (runtime) |
| `passt` | `passt` | forwarding a port to a libvirt VM's SSH (runtime) |
| `xorrisofs` | `xorriso` | the cloud-init seed that gives a VM a login (runtime) |
| `bwrap` | `bubblewrap` | `confine: bwrap` host sandbox (runtime) |
| `podman` | `podman` | container computers (runtime) |
| `distrobox` | `distrobox` | distrobox computers (runtime) |
| `Xvfb` | `xorg-x11-server-Xvfb` | browser sessions, `GSURF=1` (runtime) |
| — | `gobject-introspection-devel` | `.gir`/`.typelib` (auto-skipped if absent) |

`make install-deps` installs all of these on Fedora, Debian/Ubuntu or Arch
(`tools/clawt-install-deps.sh`, detected from `/etc/os-release`), refuses
an ostree-booted host with the list to layer, and refuses Enterprise
Linux rather than treating it as Fedora. `docs/getting-started.org` has
the Debian and Arch names.

`MATRIX_GLIB=1` (VENTURE #475; the default since 0.94.0, VENTURE #717)
builds the `libreclaw` executable with the encrypted Matrix channel, and
`make deps` refuses first, naming the Fedora package, when one of its
dependencies is missing (`tools/clawt-matrix-deps-check.sh`,
`tests/test-matrix-deps-check.sh`). Every new Matrix integration says
`backend: matrix-glib` (`clawt_integration_field_initial()`, written by
`integration.add`); one with no `backend` stays on libsoup, and a process
agent on matrix-glib is refused at start when its libreclaw lacks the
channel (`clawt_libreclaw_has_matrix_glib()`). clawtillad never links matrix-glib, orm-glib,
the vodozemac shim or SQLCipher (decision 0b6f1393,
`tests/test-clawtillad-no-matrix-glib.sh`), so an encrypted Matrix agent
runs as a libreclaw process and an embedded one is refused at render. See
`docs/getting-started.org` and `docs/integrations.org`.

Adding a dependency means adding it to `PKG_DEPS` in `config.mk`, a row
in `tools/clawt-install-deps.sh`'s table and in `docs/getting-started.org`
(`tests/test-install-deps.sh` fails on either omission), *and*
layering the package into the image. A package missing from `PKG_DEPS`
makes `pkg-config` fail for the whole list at once, which blanks
`PKG_CFLAGS` and surfaces as a misleading `glib.h: No such file or
directory`.

The GTK client is skipped with a message, not a build failure, when
libadwaita is absent -- everything else here is headless and still useful.

`clawtilla-lrg`, the libregnum client, is opt-in (`LRG_BACKEND=1`) and
builds against a libregnum checkout at `LRG_DIR` (default `../libregnum`),
never a submodule -- recursively libregnum is enormous.  It adds
`mesa-libGL-devel`, `libX11-devel`, `fribidi-devel`, `harfbuzz-devel`
(libregnum 0.39.0 and newer), `zlib-devel`,
`openssl-devel` and `readline-devel` (plus `wayland-devel` and
`libxkbcommon-devel` when present, and `luajit-devel`/`python3-devel` if
libregnum found them).  `make lrg-lib` rebuilds that checkout's archive in
place when it is missing, older than its sources, or lacks a symbol in
`LRG_REQUIRED_SYMBOLS`.  See `docs/lrg-client.org`.

`OFFICE=1` (the drawn office, `clients/office/`) implies `LRG_BACKEND=1`
and needs libregnum 0.11.1 or newer; loading a 3D level reaches
libregnum's scripting, so it also links `girepository-2.0` and `gjs-1.0`
(`gobject-introspection-devel`, `gjs-devel`).  See `docs/office.org`.

Browser sessions are opt-in too (`GSURF=1`, `GSURF_DIR` defaulting to
`../gsurf`).  clawtilla links nothing from gsurf: a session is Xvfb plus
a gsurf process driven over gsurf's control socket, because the daemon
must never link GTK.  `make GSURF=1` refuses a gsurf older than 0.5.14
and builds `GSURF_DIR` when its binary is missing; building that needs
`webkit2gtk4.1-devel` and `gtk3-devel`.  See `docs/browser.org`.

## Build Output

- `make` -> `build/release/` (`-O2 -DNDEBUG`)
- `make DEBUG=1` -> `build/debug/` (`-O0 -g3 -DDEBUG`)
- Both build types coexist.

| Output | What it is |
|---|---|
| `libclawt-1.0.so.0.1.0`, `libclawt-1.0.a` | the library; everything else is a thin client on top |
| `clawtillad` | the daemon |
| `clawtilla` | the CLI |
| `clawtilla-gtk` | the GTK4 client |
| `clawtilla-mcp-server` | serves the orchestration tools to an agent's CLI |
| `clawtilla-relay` | runs inside a gated agent's bwrap box; bridges its loopback to the egress gate and broker |
| `clawtilla-reader` | the `clawtilla` a container is given (`computer.agent_socket: read`): libc only, reads tasks over the read-only socket |
| `clawtilla-call` | one call's ears and voice: the daemon starts one for each call, and speech engines and GStreamer run in it and not in the daemon |
| `clawtilla-web` | the htmx web client |
| `clawtilla-lrg` | the libregnum client (`LRG_BACKEND=1` only) |
| `clawtilla-office` | the drawn office: a window, `--screenshot`, `--embed` for the GTK client (`OFFICE=1` only) |
| `plugins/libclawt-plugin-*.so` | bundled plugins |
| `Clawt-1.0.gir`, `Clawt-1.0.typelib` | introspection data |
| `clawt-version.h`, `clawt-default-config.h`, `clawt-bundled-skills.h` | generated headers |

## Versioning

The version lives in `config.mk` (`VERSION_MAJOR`, `VERSION_MINOR`,
`VERSION_MICRO`) and every release on master carries an annotated tag
`v<MAJOR>.<MINOR>.<MICRO>` (e.g. `v0.2.0`) on the commit that sets it.
`v0.1.0` is the baseline: the tree as it stood when this section was
written.

- **Micro** (+1): every change landing on master that changes what is
  built: bug fixes, patches, small features, new options or tools, polish
  (`fix`, `perf`, small `feat`, `refactor`). Changes that touch only docs,
  tests or tooling (`docs`, `test`, `ci`, `chore`) do not bump; they ride
  with the next release.
- **Minor** (+1, micro back to 0): a major feature (a new subsystem, a new
  page in both clients, a new kind of integration or computer), or anything
  that breaks compatibility: an IPC frame kind or member, a config key, the
  C API or ABI of `libclawt`, the GIR API, or CLI verbs and output.
- **Major**: never bumped without asking the user first.
- The library soname and GIR namespace (`Clawt-1.0`) are separate and change
  only with an incompatible API generation.

One bump per landing, the highest kind it contains: a run of commits that
lands together bumps once (minor if any is a major feature, else micro).

- **Every landing is released at once.** Each landing on master that
  changes the build bumps, is tagged and is pushed immediately with its
  tag; nothing that changes the build waits on master untagged. Tag only
  after `make gate` passes: it runs `make clean all`, `make test`,
  `make DEBUG=1 ASAN=1 clean all`, `make DEBUG=1 ASAN=1 test`,
  `make docs-check` and `make parity` in that order, with `-j` on the builds
  and the test binaries side by side, and stops at the first step that
  fails or prints a warning (`tools/clawt-gate.sh`, logs in `build/gate/`).
  A failing test is named in the summary with its log under
  `build/<type>/test-logs/`; `tools/clawt-gate.sh --from <step>` resumes.
  A fix a later run needs lands as its own micro.
- **Working directly on master** (the usual case here -- clawtilla is the
  exception to the worktree habit): bump `config.mk` in the change's own
  commit, or for a run of commits in the last one, then tag that commit and
  push it with the tag:

  ```bash
  $EDITOR config.mk                        # bump VERSION_MINOR or VERSION_MICRO
  make gate                                # the whole gate, fail-fast
  git commit                               # the message names the new version
  git tag -a v0.3.0 -m 'v0.3.0'
  git push origin master v0.3.0
  ```

- **Merging a branch** when one is used: bump in the merge commit itself
  (`git merge --no-ff --no-commit`), so the tag marks the merge and the
  branch never carries a version.
- Tag only a commit whose `config.mk` matches the tag, after its build and
  tests pass; never move or delete a pushed tag; a broken release is fixed
  by the next micro.
- **Dependencies are pinned to tags.** `deps/libreclaw` is bumped
  deliberately to a tagged libreclaw (`build(deps): libreclaw vX.Y.Z -- why`),
  which in turn pins a tagged ai-glib, and the suite runs against the new
  pin before the bump lands. Both upstreams follow the same rule: a change
  needed here lands there first, tagged, and is then pinned.
- A version bump is always pushed with its tag. Anything else still waits
  for the user to ask.

## Code Style

- C standard: `gnu89` with `gcc`
- Symbol prefix: `clawt_` (types: `Clawt`, macros: `CLAWT_`)
- Library is `libclawt-1.0`; pkg-config name is `clawtilla-1.0`; umbrella
  header is `<clawtilla.h>`; GIR namespace is `Clawt`
- GObject conventions: `G_DECLARE_FINAL_TYPE`, `G_DECLARE_DERIVABLE_TYPE`,
  `G_DEFINE_BOXED_TYPE`, `G_DECLARE_INTERFACE`
- Comments: `/* */` only, never `//`
- GObject Introspection compatible comments on all public API
- License header: `SPDX-License-Identifier: AGPL-3.0-or-later` on every file
- Header guard idiom on every public header:
  ```c
  #if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
  #error "Only <clawtilla.h> can be included directly."
  #endif
  ```
- All boxed types need `G_DEFINE_AUTOPTR_CLEANUP_FUNC` in their header
- All errors use the `CLAWT_ERROR` domain (`src/clawt-error.h`)
- Comments explain *why*, usually by naming the specific failure that
  motivated the code. Match that register -- a comment restating what the
  next line obviously does is worse than none.

## Rules That Are Not Optional

### Zero warnings

`make clean all` and `make clean test` must be warning-free on every target.
Fix warnings in the code; never quiet them by lowering GCC's verbosity.

### Event Loop

- The main-loop thread only dispatches callbacks and applies finished results. It never does I/O (file, network, IPC, subprocess, database), never waits (`_sync` calls, `g_usleep`, nested main-context iteration), and never does compute-intensive work (large parses, hashing, compression, big sorts).
- That work runs on a worker thread: `GTask` + `g_task_run_in_thread()`, a libdex thread-pool scheduler (never blocking work in a fiber on the main scheduler), a bounded `GThreadPool`, or a dedicated I/O thread with its own `GMainContext`. Workers get copied inputs and never touch loop-owned state; the completion applies the result on the loop after re-checking the entity and generation.
- This covers every loop callback: signal handlers, idles, timeouts, D-Bus methods, HTTP routes, MCP tool handlers (use deferred tools), and GTK actions. Moving a blocking call into `g_idle_add()` or a timeout does not fix it, and small or "fast" I/O is not an exception.
- Every loop-facing operation that does I/O has a test that stalls the dependency and asserts that a heartbeat on the loop keeps firing.

### The config schema is the single source of truth

`src/config/clawt-config-schema.c` defines every configuration option: its
key, type, default, allowed values and documentation comment. Generated
from it by `make config-files`:

- `data/example-config.yaml`
- `data/default-config.yaml` (what `clawtilla --generate-config` prints)
- `docs/configuration-options.org`

**Adding or changing a config option means editing the schema table and
running `make config-files`, then committing the regenerated files.**
`tests/test-config-schema.c` fails if the checked-in files have drifted, so
forgetting is a test failure rather than a slow-burning documentation lie.

Do not hand-edit the generated files. They are checked in on purpose, so
that the test can compare against them and so a reader browsing the repo
sees real content.

### Docs ship with the code

`docs/*.org` is updated in the same change as the code it describes, not
afterwards. `make docs-check` fails when a public header has an exported
symbol with no doc comment, or when a doc names a config key that no longer
exists.

Docs are org-mode. Never markdown -- this file is the exception, because
the tooling that reads it expects markdown.

### The /clawtilla skill ships with the code

`data/skills/clawtilla/` is the manual an agent reads before changing a
fleet -- the operator's own coding agent through `make install-skill`,
and the fleet's chief of staff and anyone with `tools.manage_fleet`,
`tools.office` (the custodial team) or `tools.federation` because the daemon embeds it as a
bundled skill and assigns it to them (`clawt_skill_bundled_for_agent()`).
Those agents run with no `docs/` beside them, so the skill is their only
copy of the truth, and a stale one is followed. **It is docs, and it is
updated in the same change as the code**, like `docs/*.org`:

- **A config key** is handled for you: `make config-files` regenerates
  `references/config-keys.md` and `references/config/<section>.md` from
  the schema, and `tests/test-config-schema.c` fails on drift. Never edit
  those by hand. A key whose *behaviour* needs explaining (a relation, a
  restart it needs, a trap) also gets a sentence in the topic reference.
- **A `clawtilla_*` tool** goes in `references/mcp-tools.md` or
  `mcp-tools-2.md` with its arguments, gate and action class.
- **A CLI command or verb** goes in `references/cli.md` / `cli-2.md`, and
  in `references/recipes.md` when it is how a common change is made.
- **A new feature or subsystem, or a new `docs/*.org`** gets its concepts,
  commands and gotchas in the matching topic reference (or a new one,
  linked from SKILL.md's table) -- written for an agent that has to *do*
  something with it.
- **A changed rule** (what needs a restart vs a reset, a permission's
  default, what is refused and why) is corrected wherever the skill states
  it; grep the skill for the old wording.
- **A new agent-facing role or permission** that should carry the skill
  is added to `clawt_skill_bundled_for_agent()`.

`tests/test-skill.sh` fails `make test` when a registered tool, a
top-level CLI command or a `docs/*.org` is missing from the skill, a link
is broken, a reference is unreachable, or the install round trip breaks.
It cannot see a *wrong* sentence, so verify what you write against the
source the way the rest of this file asks. Every file under
`data/skills/` is embedded in the daemon (`BUNDLED_SKILL_FILES` is a
`find`), and a daemon replaces its older bundled copy whole, so a file
removed here is removed from the fleet too.

### Tests stay hermetic

A test that reaches anything resolved from HOME or the XDG directories --
the skill library's `~/.agents/skills`, `~/.claude`, a config default -- runs
with `G_TEST_OPTION_ISOLATE_DIRS` (test-venture does), so it never reads or
writes the operator's own. Not every binary: isolation moves XDG_RUNTIME_DIR
(ssh control sockets then outgrow the kernel's 107 bytes) and XDG_DATA_DIRS
(GSettings schemas vanish), which six other tests rely on.

`make test` must pass with no network, no podman, no libvirt and no
compositor running. Anything needing real infrastructure goes behind
`CLAWT_TEST_INTEGRATION=1` and runs under `make test-integration`.

Tests are `tests/test-*.c`, picked up by wildcard -- adding a file is
enough. Fixtures and golden files live in `tests/fixtures/` and are found
via the `CLAWT_TEST_FIXTURES` define, never by guessing at the cwd.

`tools/clawt-test-floor.sh` fails the suite when suspiciously few test
binaries ran, because a green run that built almost nothing still looks
green. Raise the floor as the suite grows.

`tools/clawt-test-litter.sh` fails a **green** run that left a temporary
directory behind. Clean up with `clawt_test_remove_tree()`: `g_rmdir()`
does nothing to a non-empty directory and `g_unlink()` on the file leaves
the directory above it, so a fixture ending in either looks tidy and is
not -- three did, and 2710 directories built up in `/tmp` over six days
of green runs. It compares each test against itself, because a
*failing* test's directories are evidence and must stay. It sees only that
test's directories: `make test` gives every test a private `TMPDIR` of its
own and `g_get_tmp_dir()` honours it, so two tests running side by side,
or two worktrees building at once, cannot see each other's fixtures.
Sharing `/tmp` made every parallel build a false failure. A `g_test_add()`
teardown is not the answer: a failed `g_assert` aborts, so no teardown
runs on that path either. `clawt_test_remove_tree()` waits for the store
writer first: a tree removed with transcript lines still queued was
re-created by the writer a moment later, but only on a loaded machine.

`tools/clawt-test-children.sh` fails a **green** test that left a process
running (`LEAK`): still in the process group `timeout` gave the test, or
carrying its `TMPDIR` or a `HOME` under it. `PR_SET_PDEATHSIG` reaches the
process it was set in and nothing that process forks, so a fake agent
whose trap exits without its backgrounded `sleep` orphans it to init --
102 per release suite had been, under green runs. A fixture shell that
backgrounds anything kills `$(jobs -p)` in its trap; a test that kills a
tree it made kills the leaves, not just the root.

`make test` runs the binaries side by side (`tools/clawt-test-run.sh`), so
a test case asserting an upper bound on wall-clock time is marked
`clawt-test: serial /its/path` in a comment beside it and runs alone after
the rest; a marker with no path makes the whole binary serial. Mark such a
test rather than loosen it, and a test that fails in the parallel run and
passes alone needs a marker or a load-proof bound, never a retry. A marker
naming a path the binary does not list fails the run.

## Architecture

```
ClawtDaemon (owns everything; clients hold no transports)
├── ClawtConfig            (clawtilla.yaml -> per-agent libreclaw config.yaml)
├── ClawtAgentManager
│   └── ClawtAgent
│       ├── ClawtAgentRuntime   (process: supervised libreclaw child
│       │                        embedded: lc_app_new_embedded in-process)
│       ├── ClawtComputer       (none | host | container | vm, + desktop add-on)
│       ├── ClawtMailbox        (durable SQLite queue, survives a stopped agent)
│       └── ClawtLink           (bridge-protocol connection to the agent)
├── ClawtRoomManager       (agents are managed as chats)
├── ClawtTaskManager       (delegation, each task its own libreclaw session)
├── ClawtMcpTools          (orchestration tools served to agents over their link)
├── ClawtPluginManager
├── ClawtBroker            (the integration broker, AnythingMCP or Jentic One,
│                           in podman; made only when broker.enabled is on)
├── ClawtLinkServer        (agents dial in here)
└── ClawtIpcServer         (CLI / GTK / web dial in here)
```

Message flow: client -> `ClawtIpcServer` -> `ClawtMailboxRouter` (loop
safety applied *before* enqueue) -> the target's `ClawtMailbox` -> drained
into `ClawtLink` when the agent is running -> libreclaw's clawtilla channel
-> the agent.

The daemon owns every agent process, credential and socket. Clients are a
fold over one event stream plus typed commands. Keep it that way: it is
what makes the GTK client, the web client and an in-process cmacs embed all
the same program.

## Tasks are written through to the store

`tasks.db` (`ClawtTaskStore`, src/task/clawt-task-store.c) is the truth for
tasks, their journal, notes, links and held deliveries. Every change to a task
goes through `ClawtTaskManager`, which saves before it emits `task-changed`; a
field set outside it (a delegation's room or model, a handoff's owner) is
followed by `clawt_task_manager_save()`. Restored tasks are loaded before
anything listens, so a restart emits nothing. Ask the state predicates
(`clawt_task_state_is_finished()`, `_is_active()`, `_is_cancellable()`,
`_is_retryable()`) instead of comparing states. The managed regions an agent's
profile files get (`# BEGIN clawtilla ...`) are rendered only for what is on
for that agent, are byte-capped, and are written only when their text changes.
See docs/tasks.org.

## The VENTURE mirror observes; it never steers

Task code knows nothing of VENTURE. `clawt_task_store_save()` and
`clawt_task_store_add_note()` write a `venture_outbox` row in the same
transaction as the change, when `clawt_task_store_set_mirror()` is on, and
`ClawtVentureMirror` (src/integration/clawt-venture-mirror.c) drains it on its
own timer. Do not call the mirror from task, delegation or turn code, and do
not make anything on an agent's path wait for it: a new thing to mirror is a
new outbox row kind, written where the change is stored. Every write goes out
as the agent it is about, with that agent's own token -- never borrow another
agent's account to reach a repository it cannot see. A new call or key the mirror
reads is added to the table in docs/venture.org and to
tests/test-venture-contract.c, and VENTURE's recorded
shapes copied into tests/fixtures/venture/ (`make check-venture-contract`
diffs them). See docs/venture.org.

## Federation: the envelope is the security, not the pipe

Fleets link over a Cloudflare tunnel, a tailnet, a LAN or a socket (docs/federation.org), and every request *and every answer* between them is a signed envelope (`src/federation/clawt-fed-envelope.c`). Rules that keep it true:

- **One verification path.** Everything another fleet sends -- the HTTP listener, the IPC port's `fed.*` frames -- goes through `receive()` in `src/core/daemon-federation.c`: known fleet, unretired key, clock window, addressed to us, signed for this route, digest, signature, then the replay guard, then the nonce is put on disk, and only then is the body read and acted on. A new door calls it; it never checks a stamp itself.
- **The nonce is written off the loop, and the envelope waits for it** (VENTURE #938). `ClawtFedLog` writes `log.db` (nonces, audit) on one thread in arrival order; `on_nonce_stored()` acts on the oldest `FedArrival`. Anything checked before the write is checked again after it (`still_holds_key()`, the link's status), because a revoke, a rotation, a closed connection or a stop may have come between. The outbox, holds, ticks, costs and shares stay in `federation.db`, on the loop, by decision: each is something already said yes to. Never write `log.db` from the loop, nor `federation.db` from a thread.
- **A fleet that dials us hears everything down its own connection, and the link's own life too.** A peer with no endpoint is reached only by `push_envelope()` (IPC *and* its WebSocket), never an IPC-only push; and `on_link_push()` must apply what changes the link -- `revoke`, `rotate` -- not just audit it. Both were missing until 0.73.2: a revoked fleet that dialled in kept saying hello into a 403 for ever. `/fed-link/*/revoke-reaches-dialler` tests it.
- **Pushed is not arrived.** A push has no answer, so an outbox item that went down a peer's own connection stays queued until the peer's `ack` names its `push` token (`push_arrived()`), or, from a fleet older than 0.106.0, until its `delivery` or `task.state` does. The receiver acks only after acting *and* recording the token (`note_heard()`), and takes each token once. A new kind that is pushed goes through `enqueue()`, never straight to `push_envelope()`.
- **Speak to a peer with the key it knows.** `key_for()` picks the key to sign and seal with, per peer: a fleet a rotation has not reached yet (`fed_untold`) knows only an older one, and `tell_rotation()` catches it up. Never sign for a peer with `self->fed_key` directly. A fleet id is the *first* key's fingerprint, so a stranger's key is judged by `keys_of_fleet()`, never by comparing a fingerprint.
- **An alias is one fleet's for good.** Rooms, tasks and costs are filed under it and outlive the peer's record; `alias_is_free_for()` decides, at every door that adds a peer.
- **A link that ends goes through `end_link()`**, whichever side ended it: open tasks, holds and the outbox are settled there.
- **A fleet connection is not a client.** `dispatch_line()` lets a `fed.hello` connection send `fed.*` frames only and never gives it the event stream. Do not add a federation handler that reads the connection's device or owner state.
- **Another fleet is never the operator.** `clawt_sender_may_post_anywhere()` is the allowlist (operator, system, integrations); a remote sender is `fleet:ALIAS:AGENT` and held to room membership.
- **Grant fields are a table** (`clawt_fed_grant_field_count()/_nth()`); a new one is a row there, and the CLI, the three editors and `explain` pick it up. Limits are integers.
- **Plain text is decided by `clawt_fed_transport_check()`**, never by a caller: loopback and tailnet yes, LAN with `federation.allow_lan_plaintext`, public never.
- **Keep-alives are not activity.** Successful hellos and pings are not audited, or every client's Federation page redraws every few seconds.
- **A conversation with another fleet is a `fed:ALIAS:LOCAL:REMOTE` room, and the bus is the wire.** What our side says there is forwarded by `forward_from_room()` (only the local member speaks for us; clawtilla's own notes never cross); inbound goes through `receive_message()`, which judges it against *our* grant to them -- reach (an ongoing conversation is not re-judged), `max_hops_in`, `messages_per_hour`, then the `message` mode, holding `ask`/`review`/`hand_back` as a `fed-hold-*` decision persisted in `federation.db`. Every outcome reaches the sender as an answer or a `delivery` envelope; never drop one silently. Remote words reach an agent only through `clawt_fed_fence()` under a preamble, with the room recording the raw text (`clawt_message_set_delivered_body()`).
- **A peer's name is a peer's words.** What a fleet calls itself, its owner or an agent goes through `clawt_fed_plain_name()` where it comes in and into no preamble: those say our alias. What it writes on a proxy (result, reason, progress) reaches an agent through `clawt_fed_task_words()`, which fences it.
- **An answer invites nothing.** A forwarded agent message invites a reply only when it was sent on purpose (`fed_invites`, set by `clawt_daemon_federation_send_ref()`) or by the operator; anything else is an answer, delivered with `invites_reply` false so two fleets' agents cannot sign off at each other. A `fleet:` sender never renews the pair budget.
- **Delegated work is two tasks and one wire id.** The delegator keeps a proxy (assignee `AGENT@ALIAS`, `remote_peer`), the doer a real task (origin `fleet:ALIAS:AGENT`); both carry the proxy's id as `remote_task`, so `task.state` and `task.cancel` need no mapping. `on_fed_task_changed()` is the one place either side reports; a cancel whose `cancelled_by` is `fleet:` is not echoed back. A proxy is carried by the other fleet (`task_is_carried()`), never orphaned by a restart.
- **A cap is a policy answer, at every door.** `clawt_daemon_federation_cap()` is consulted by `policy_mode()` (clawtilla tools) and `policy.check` (the CLI's own tools) alike, through `clawt_fed_policy_stricter()`; a third door that decides a call must ask it too. That is why federation on installs the permission hook for every agent.
- **A good signature on a post is half the check.** `judge_post()` also holds the author block against the post's own room, id and speaker, and decides whose word it is; show its `out_ref`, never the host's name for a fleet we know.
- **A shared room has one host, and the host fans out.** `fan_out_room()` sends a word to every sharing fleet but the speaker's; a joined fleet's mirror (`fedroom:HOST:ROOM`) is a record that wakes nobody, and only its operator's or its agents' own words go back. A remote speaker is made a member before its word is routed or recorded -- the router's membership check is the reason, and recording into a mirror failed silently until it was. Transcripts answer only from `fed:` conversations with the asking fleet, never another room.
- **A task another fleet gave us is composed by one function.** `clawt_fed_assignment_message()` writes sender, preamble, fence and room; the start, a retry, a restart and a stop all call it, and a rescue or replay hands back the item it made. A `fleet:` origin never becomes `user` (`retry_sender()`, `requeue_sender()`). Quoting such a task goes through `clawt_fed_task_asked()` (prompt, title, reason) or `clawt_fed_task_words()` (result, progress); in one line, `clawt_fed_task_excerpt()`. `/fed-link/given-work-stays-theirs` walks every door; a new one is a step there.
- **A room post is signed for its host.** `host`/`host_sig` in the author block name whose room it is; `judge_post()` refuses another's, and an author that signs none wakes only agents already in the mirror. What was taken is remembered under the host too (`signed:HOST/ROOM/ID`). An unlinked author the host calls by a name of ours is `AGENT@unlinked-ID` and wakes nobody.
- **A hello does not decide alone where a peer is dialled.** `take_endpoint()`: never over `endpoint_confirmed` (the operator's), and only what `clawt_fed_endpoint_move_check()` allows; the Access secret goes with the host.
- **The outbox and `heard` are written a row at a time**, a batch in one transaction (`outbox_batch()`); nothing rewrites the table. `heard` is capped per fleet, so no fleet can have another's forgotten. A push is acknowledged only when the row that says it was taken is written.
- Tests: `tests/test-fed-*.c`; the two-daemon test runs every scenario over HTTP and IPC through one table, on unix sockets (loopback TCP is integration-only, `tests/test-ipc-tls.c`).

## Remote view: the operator's screen, one room at a time

The eye beside a client's composer offers the room's agent tools that run on the client's machine (docs/remote-view.org). Three rules keep it safe:

- **A call answers late, never on the main context.** `view.rpc` is deferred and answered from `ClawtViewDesk`'s callback: the client's `view.result`, the call timeout, or the lease ending, exactly once. `ClawtViewHost` captures and talks to gowl and cmacs on workers. `tests/test-view.c` asserts that an unrelated timer keeps firing through a slow call; keep it that way.
- **The drive table is the only list.** `clawt_view_tool_class()` decides observe or drive. gowl's half is the desktop add-on's `observing_tools[]`, never a copy; anything unknown is drive. A new endpoint tool that only looks is a row there, and in the fixture under `tests/fixtures/view/`.
- **A lease is per room, for one named agent, on one connection.** A call with no room is off, not a guess. Calls go to the offering connection alone, and its close ends the lease (`ClawtIpcServer::client-closed`). Push a frame to one connection with `clawt_ipc_server_push_to()`, never by broadcasting.

## Calls: the daemon has the words, never the sound

A call (docs/calls.org) is a session, a `clawtilla-call` helper and the notes between them (`src/core/daemon-call.c`). Rules that keep it safe and quick:

- **No media on the main loop.** `clawt-call-pipe.c` copies bytes on threads and looks inside none. `/call/loop-runs-on` floods a call and asserts an unrelated timer; a feature that needs a frame's contents belongs in the helper.
- **What ends a process stays in the helper.** sherpa-onnx aborts on a model of the wrong kind, and GStreamer plugins are other people's. Never open a speech model in the daemon or a client; `call.check` runs the helper too. And the helper leaves by `_exit()`: returning from `main()` takes that library down under its own thread, which may still be making a sentence (VENTURE #1073).
- **Speech approves nothing.** The caller's words go through `clawt_mailbox_router_send()` as any message and answer no decision. `tests/test-call-policy.c` says every word an approval could be.
- **A turn that was dropped must not take new words.** Whether a call's delivery is steered is the call's to say (`ClawtTurnShape::steer`), and never `agents.steer`'s: only the call knows which turn is still heard, and words joined to a turn nobody is listening to are never answered aloud.
- **Heard is not sent.** `PLAYED` is sent when a sound has come out of the speaker, and is how the agent is told where it was cut off. A new client answers from the completion of the write, as `ClawtCallPhone` does, never on arrival.
- **An ended call has one more turn**, the summary, and its session is archived after it. What ends a call goes through `clawt_call_end()`, once; the seat is freed in `seat_close()` alone.
- **A call object's `session` is a name; `sid` is the id.** A client that opened the call's session by the first found nothing, silently.
- **What a call shows is dropped the moment it is turned off**, in the helper, so nothing asked later can return it. Camera and screen start off in every call, in every client.
- **A Matrix call is in the agent's libreclaw, never the daemon.** It has the keys; the daemon gets sound on a media connection like a client's (`src/core/daemon-call-matrix.c`), and `clawtillad` still links no matrix-glib. Whose ring counts and who is heard is decided there too, by the rules for messages (`may_speak`), so a new rule about messages is one about calls.
- **A voice model gets three tools and no fourth.** `ClawtCallRealtime` asks the agent by the same `ask` note a caller's words make, so permissions, rules and budgets need no second copy. Never hand it a tool that acts, and refuse a name it makes up. `tests/test-call-realtime.c` builds the .c in on a fake voice; the real one is dialled in `test-call-realtime-live.c`, behind `CLAWT_TEST_INTEGRATION`.
- **What the voice and the caller say is recorded, never sent** (`keep_words()`), and reaches the agent fenced with its next question. An answer that arrives while the service is being dialled again is kept for it: a stopped voice drops what it is told in silence.
- **There is one ring, and `settle()` ends it.** `daemon-call-ring.c` answers the agent's tool exactly once whichever door ended the ring. The ring's id becomes the call's.
- **A name on a call is a caller's words.** `with` is cleaned before it is shown and never put in a preamble as an instruction.
- **Agents join with legacy membership**, so a homeserver that names only `m.livekit` cannot hold their calls. `clawt_matrix_rtc_check_async()` looks where matrix-glib looks, in that order, and stops where it stops; change both together.
- **`tests/test-call-matrix-integration.sh` is the only check that hears.** The hermetic suites have no media. Run it (both `CLAWT_CALL_STACK`s) when libreclaw, matrix-glib or anything in `src/call/` moves; its image versions are the ones docs/calls-matrix.org names.
- **A new speech model is a row in `clawt-call-models.c`** with its checksum, and only after somebody has listened to it.

## Shapes That Keep Recurring

These are the patterns behind most of the bugs this project has had. Each has
happened at least three times. They generalise; the API notes below do not.

- **Grep for the caller, not the implementation.** A factory nothing calls, a
  signal nothing connects to, a limit nothing increments, a flag with one
  clearer on a path that guarantees the clearer never runs -- each was correct,
  tested in isolation, and reached nobody. When something works standalone and
  not in the product, find the wire before debugging the logic.
- **A rule enforced at one call site is a rule about that call site.** "An IPC
  handler must not wait on the network" was applied five times to five callers
  before it was applied to the function. Fix it where the wait is, not where
  somebody noticed it.
- **A test can encode the defect as the intention.** Three have: `argv[0] ==
  "qemu-system-x86_64"`, a hop depth asserted zero after a reply, an assertion
  that two files are always written when there are three. All were found by
  running the whole suite after an unrelated change, never by reading.
- **Two backends can agree by accident, and the feature gets demonstrated on
  the lucky one.** qemu gives a guest a VGA adapter and libvirt does not;
  Fedora ships the extensions directory and Debian does not; the container pod
  module reads both argument marshallings and distrobox read one. Verify on the
  backend that is the default, not the one that is convenient.
- **A decision recorded with a reason can outlive the reason.** The `ssh_user`
  default rested on a uid-mapping claim that was false, and only booting a
  guest showed it. Re-check the fact, not just the conclusion.
- **Never hand-maintain a list of an option's values or keys.** Walk the schema
  or the library's own enumeration. Every hand-written copy has drifted:
  three key tables, two colour-scheme lists, three integration key lists.
- **A check finds the layer it looks at.** `make parity` reported OK through
  four separate gaps, each at a layer it did not compare. Say what a check
  cannot see rather than implying it is complete.
- **A warning about a mistake a control makes is a bug report about the
  control.** If the answer to a bug report is an instruction, ask whether the
  software should have needed to give it.
- **A comment naming a failure is not a fix for it, and reads exactly like
  one.** Three did, and each was the bug it described sitting directly above
  the code that performed it: `write_secret_file()` says "returning success
  here produced an agent whose configuration named a credential file that was
  never written" and then `return TRUE`; the log ring says "redacted on the
  way in, not on the way out" beside a `g_signal_emit` of the raw line; the
  guest-desktop fallback says an agent driving the user's screen when it was
  told to drive its own VM is "the wrong way round to be wrong" and then falls
  back to the host with `allow_input` intact. All three survived review
  because the sentence you read is the sentence you would have written about
  the fix. Read the code under the paragraph, not the paragraph.
- **A predicate with one FALSE and five reasons is not an answer.**
  `libvirt_has_domain()` returned FALSE for no bridge, a module that would not
  load, a failed call, a reply with no list and a reply that was not JSON --
  and callers spent it as "there is no such domain", so an unreachable
  libvirtd turned removing a computer into deleting a possibly-running guest's
  disk and reported that guest as cleanly stopped. Same shape as `qemu-img`
  and the 404: separate "it said no" from "it did not say", in the function,
  and make the caller that destroys something ask for the second.
- **A technique an agent explains back to you belongs in the software.**
  `DISPLAY=:0 firefox`, `tesseract -- tsv` for click coordinates, `echo >
  /dev/console`: each was discovered by an agent burning a session, and each
  was a missing feature or a missing sentence in a workspace file.
- **A scalar cannot describe N things, and a flag is a count of one.** The
  turn state -- depth, origin, whether the closing text is sent -- was one set
  of fields plus a boolean saying "a delivery set the next turn up", spent by
  the first turn after it. A peer sending five messages produced five turns,
  one described and four looking like turns nothing delivered into: `max_hops`
  unreachable, closed exchanges answered, and `clawtilla_message_user`'s guard
  silently off. Every symptom reported separately; one cause. Count the
  producers before choosing the shape of the state.
- **Saying ok about the wrong thing is worse than saying nothing**, because it
  sends the reader to investigate a different layer.
- **Verify by running it, and check what the harness holds constant.** A
  before/after that loads the same stylesheet in both arms is not a before.
  A synthetic driver removes the platform when the platform is what you are
  testing.
- **A symbol resolved against a rebuilt binary is not evidence.** gdb names a
  frame from whatever file is at that path *now*, and it does not have to be
  the file the process mapped -- one crash was symbolised from a copy at a
  different path, of a build made nine seconds before the fault, in which the
  function had moved 0x20. Rebuild the revision the process actually ran and
  check the address still lands where the trace claims, before diagnosing
  anything from it. Here it did, and the fault address turned out to be the
  answer on its own: an absolute PC equal to a PLT stub's second instruction
  is a GOT slot read without its load bias, which is a mapping that lost its
  relocations, not a logic bug.
- **A tool that reads back what a client just wrote is not a second opinion
  when both read the same field.** `podman inspect` reports a mount's `:z`
  while the container is `created` and reports nothing once it has started,
  so comparing a wedged container with running ones manufactures a
  regression in the code that renders them. Twice now. State-match the
  probe: create, inspect, start, inspect the same container.
- **A wall built without the door the check says is there.** Three times now,
  a permission was honoured by the *argument check* and by nothing that
  builds the sandbox: `deny_paths` was inert under `confine: bwrap` while the
  agent was told the path was off-limits, and then `mount_paths` was too --
  bound nowhere, so `computer.exchange` (on by default) was absent from every
  bwrap agent's namespace while `describe_mounts()` told it where to look.
  The predicate and the builder are two answers to one question. When one
  grants a path, grep the other for the path's spelling.
- **A member name is not checked by anything.** A client reading `status`,
  `type`, `scopes`, `exit_status`, `guest_path` or `result_inferred` off a
  reply that sends `connected`, `provider`, `granted_scopes`, `exit`, `path`
  and a JSON boolean gets its fallback, silently, on every call -- so a
  working connector read "not authorised", a successful command drew a red
  `failed`, and the caveat on an inferred task result was unreachable. The
  producer is a `json_builder_set_member_name()` away; read it rather than
  the name that sounds right. And a *typed* reader is half the check: reading
  a JSON boolean with the string reader is the same bug with no misspelling
  in it, and that one silently *wrote back* `enabled: false` on every routine
  and trigger somebody opened and saved.
- **A cast macro is a runtime check, so the compiler cannot help.**
  `ADW_ACTION_ROW()` on an `AdwEntryRow` or an `AdwExpanderRow` compiles,
  logs two criticals and does nothing; twenty-two had accumulated, including
  every explanatory subtitle in three editors and both urgency badges on the
  Decisions page. `gtk-decisions.c` even carried a comment saying
  AdwExpanderRow is not an AdwActionRow, ten lines above two casts of it to
  one. `make adw-row-cast` checks it now, per function, because `row` is
  reused for both kinds within a file.
- **libadwaita reads a row's, group's and banner's text as markup.** A
  message holding `<` or `&` then draws an *empty* row, with nothing
  logged that names it. Text that is not fixed goes through
  `clawt_gtk_set_row_text()` and the helpers beside it; `make gtk-markup`
  checks, as part of `docs-check`.
- **A synchronous request from inside `notify::active` takes the switch
  away while GTK is still setting it**, and putting the switch back from
  there recurses. Do the work from an idle, as
  `on_agent_integration_toggled()` does.
- **A limit applied after the read is not a limit.**
  `g_data_input_stream_read_line_async()` *grows its buffer* until it finds a
  newline -- doubling past whatever `g_buffered_input_stream_set_buffer_size()`
  was set to, which is verifiable in ten lines and was assumed rather than
  checked. So the IPC server's frame cap was a check on memory it had already
  committed, reachable pre-authentication from the tailnet the daemon binds
  by default. Bound the accumulation, not the result.
- **A guard threaded through every recursive call and never read.**
  yaml-glib's `convert_yaml_node()` was handed an `anchors` table, passed it
  down, destroyed it at the end, and never inserted into or looked up: a
  27-byte self-referential document killed the process, and a 493-byte one
  exhausted four gigabytes. Same shape as a factory nothing calls, except the
  parameter list makes it look wired. Grep the *body* for the parameter.
- **A test with one key cannot see a shared-scalar bug.** Every
  `ClawtTurnWatch` test used one agent, and the budget was one field for the
  whole table -- so an agent's own tool call re-armed its watchdog with
  whichever agent began a turn last, and `turn_timeout_seconds: 0` on any
  agent set every other running agent's deadline to now. Where the state is
  keyed, the test needs two keys.

### Verifying a fix, without fooling yourself

- `make test` does **not** relink the daemon; plain `make` does **not** relink
  `build/release/tests/*`. Build the specific binary and read the build output,
  not its exit status.
- Hiding a build behind `>/dev/null` makes a revert-proof meaningless: the
  sabotage failed to compile and the old binary passed. Grep the output for
  `error` at minimum. A diagnostics filter matching `file:line:col:` misses
  linker errors entirely.
- Do **not** `git checkout` a file to undo a test mutation -- it discards
  uncommitted work. Copy aside and copy back.
- Read the kernel's answer, not a string: `pgrep -af` matches the probe's own
  command line, `$!` after `setsid` is not the process you started, and
  `pkill -f` kills the invoking shell. Use `ss -ltnp` and `/proc/<pid>/exe`.
- A test that passes five times is not a test that cannot race. Check whether
  the mechanism it depends on actually works.
- A test that can hang is worse than one that fails. Give any nested wait a
  watchdog.

## GLib and GObject

### Main contexts -- six APIs have hit this

`g_timeout_add_seconds()`, `g_idle_add()`, `g_task_new()`,
`g_data_input_stream_read_line_async()`, `g_subprocess_wait_async()` and
`g_socket_listener_accept_async()` all take the **ambient** context. For an
embedded daemon that is a loop nobody runs, and dispatching a source does
**not** push the source's own context. Use `clawt_timeout_add_seconds()`, or
`g_idle_source_new()` + `g_source_attach(source, context)`, and push the
context explicitly around `g_task_new()`.

Capture the context in the function that **attaches the source**, not at its
callers -- naming it at the call site has failed five times. A context captured
only on a success path is NULL on the failure path that needs it.

`GTask` pushes its own context around its callback, which makes some of this
work by luck depending on how the caller was reached. That is not a plan.

**libsoup is the seventh, and it is stricter.** A `SoupSession` is bound to
the context that was thread-default when it was *created*, and libsoup
attaches new sources to the thread-default from inside its own callbacks --
so a session built under the process default and used from another context,
or a session's context iterated without being pushed, sends its request and
never reads the answer. No error, no warning; measured in a ten-line program
before it was believed. `web_call_start()` pushes the tools' context
*before* it asks the search hook for a client, and the web-research test
pushes the context for the whole wait, as a running daemon does.

**libsoup's connection idle timer disconnects a connection that is in
use.** `idle_timeout()` (soup-connection.c, 3.8.1) calls
`soup_connection_disconnect()` without checking the state, and taking a
pooled connection disarms the timer with `g_source_set_ready_time(-1)` --
which does nothing to a source `g_main_dispatch()` already collected as
ready in that iteration. A request that picks a connection up in the
iteration its timer falls due loses it: it hangs for ever, or, with its
headers already read, the process aborts in
`soup_message_io_get_response_istream()` (VENTURE #396; a 60-second poll
against the 60-second default made it routine). Every session is made by
`clawt_http_session_new()` / `_with_options()`, which switch the timer
off; `tests/test-http-constructors.sh` refuses any other, and refuses
re-arming it.

**A blocking API taken onto a worker thread must bring its own context.** A
worker started by `g_task_run_in_thread()` has no thread-default, so anything
that reaches for one gets the **global default** -- the loop the window is
running. `clawt_connection_probe()` did, and then called
`g_main_context_iteration()` on it from the worker: with the main thread
holding the context the push failed with a pair of GLib criticals, and with
the main thread idle the acquire *succeeded* and the worker dispatched GTK's
own sources. The second is the dangerous one and it is silent, so the test
asserts the caller's sources were **not** dispatched rather than that no
critical fired.

### Other GLib facts

- `g_task_new()` refs its source object, so it must be a GObject. Carry a
  non-GObject in the task *data* and pass NULL as the source.
- Anything handed to `*_async()` must hold a reference to what the callback
  will touch.
- `g_enum_get_value_by_nick()` **asserts** on a flags type; use
  `clawt_flags_from_nick()`. Its case-insensitivity varies by GLib version, so
  `clawt_enum_from_nick()` does its own comparison.
- `g_ptr_array_copy()` carries the source's element-free-func, so a shallow
  copy owns the elements twice. Copy into a plain `g_ptr_array_new()` to
  reorder.
- `g_date_time_format("%e")` pads with U+2007 FIGURE SPACE, which `g_strstrip`
  cannot reach. Use `%-d`.
- `sockaddr_un.sun_path` is 108 bytes. A longer path does not fail at bind
  time; `clawt_check_socket_path()` refuses it up front.
- `/dev/urandom` or nothing for anything that must be unguessable. `g_random_*`
  is a Mersenne Twister -- a predictable PKCE verifier is no PKCE at all.
- A `*/` inside a C comment ends the comment. Cron expressions with a step
  (`0 */6 * * *`) cannot be written in a block comment.
- A generated version header must list `config.mk` as a prerequisite, not just
  its `.in` template.
- Prefix `cd` with `CDPATH=` in any script, or the resolved directory is echoed
  into a command substitution.
- **`f(g_bytes_get_data(b, &length), length)` reads `length` before the
  call that sets it** -- the order of a call's arguments is unspecified,
  and gcc on x86-64 goes right to left. The HTTP connector bridge did
  exactly this, so every successful reply from every remote connector was
  an empty string, dropped in silence; only running a real server through
  it showed it. Two statements.
- A shared `SoupSession` cannot carry per-request state. Parking a pointer on it
  with `g_object_set_data()` breaks the moment two requests are in flight,
  which for a room listing is immediately. Allocate a struct per request.

### In tests

- `g_test_expect_message()` makes every **other** message fatal too. Swallow
  warnings with a handler and restore `g_log_set_always_fatal()` around the
  call.
- Iterate the context after stopping a `GSocketService`, or the whole socket
  stack reports as leaked.
- Every `clawt_daemon_stop()` in a test is followed by
  `clawt_test_daemon_stopped()` (`tests/clawt-test-util.h`), before that
  last iteration. Stop does not wait for the Grok store worker, and an
  open queued at start that finishes after the iteration attaches its
  GTask's completion to a context nobody iterates again: context, source
  and task hold each other, and ASan reports them as leaked -- only on a
  loaded machine, which the parallel suite is. test-grok, which holds the
  worker on purpose, is the exception.
- A thread parked in `accept()` outlives an autoptr listener. Cancel and
  `g_thread_join()` before the listener goes.
- `g_setenv()` does **not** reach an agent's child -- the runtime builds the
  environment from an allowlist. Use the agent's own `env:` block and check
  `/proc/<pid>/environ`.
- Point `XDG_DATA_HOME` at a temporary directory in `main()` **before**
  `g_test_init()`; `g_get_user_data_dir()` caches on first use.
- A fixture must pin `daemon.state_dir`, `daemon.socket` **and**
  `defaults.workspace_root`. The last defaults to `~/.clawtilla/agents`, so a
  test that creates an agent scaffolds it into the real fleet.
- A skip-probe is code. One that names no connection started a pod module
  against the machine's own podman, which `make test` must never need.
- The hermetic claim is checkable: `unshare -rn <test-binary>`.
- The suite runs as root too, and root goes past a file's mode. A binary
  that proves something with `chmod()` calls `clawt_test_obey_file_modes(argv)`
  (`tests/clawt-test-util.h`) first in `main()`, which gives up the
  capability that lets it; never `if (geteuid() == 0) g_test_skip()`.
- A test that needs a GStreamer element asks `CLAWT_TEST_HAS_PNGENC()` or
  its like (`tests/clawt-test-gst.h`), and the element has a row in
  `tools/clawt-test-deps-check.sh`, which `make test` runs first.
- A file being there is not the daemon knowing of it: a worker writes it
  and the loop is told afterwards. Wait for what the daemon says (an
  agent's state, `clawt_task_scopes_get_probing()`), not for the file.
- **`make test` runs with `HOME` pointing at a path that does not
  exist** (`$TMPDIR/no-home`), so every default that names the home
  directory -- `skills.extra_dirs`' `~/.agents/skills`, `skills.dir`,
  anything later -- reads nothing and a test that writes there shows up
  as litter. The first sign was a test passing on a machine with an
  empty `~/.agents/skills` and failing on the author's, on a skill the
  test had never heard of. Never `rm -rf "$HOME"` to clean up after it.
- **A default that names the home directory is a write into it.** Bundled
  skills were installed into `skills.dir`, which defaults to
  `~/.clawtilla/skills`, so every fixture that did not pin it wrote into
  the real one -- and nothing failed, because writing succeeded. Anything
  the daemon writes for itself goes under `<state_dir>`; a key the person
  owns is read, not populated.

## The Dependency Libraries

### libreclaw

- `lc_app_new_embedded(config_path, main_context, shared_pod_engine)` is the
  supported in-process route. `lc_app_run()` on an embedded instance returns
  after setup.
- **Its timers used to miss that context entirely.** `lc_app_start_embedded()`
  pushes the caller's context and said the push made
  `g_source_attach(src, NULL)` pick it up; it does not, and neither do
  `g_timeout_add*()` or `g_idle_add()` -- a pushed thread-default reaches
  `g_task_new()` and the `*_async()` family and nothing else. So under
  `runtime.type: embedded` the matrix reconnect, the email poll, the session
  reap, the cron minute tick, the delivery-queue retry, the clawtilla-channel
  reconnect and three heartbeats never fired, silently. Fixed upstream with
  `lc_timeout_add*()` / `lc_source_remove()` in `util/lc-source.h`, which read
  the context where they attach; `tests/test-source-helpers.sh` fails the build
  on a bare `g_timeout_add()`. Same shape as `clawt_timeout_add_seconds()` here,
  and worth remembering when reading any dep's timer code.
- **Anything unguessable comes from the kernel there too.** Its API server minted
  bearer secrets with `g_uuid_string_random()` -- the global `GRand`, a Mersenne
  Twister -- and echoed the same stream as `X-Request-Id` on the *401* path,
  before authentication. `lc_secret_new_hex()` and `lc_secret_equals()` now.
- `lc_app_new()` does **not** load the config despite its doc comment.
- Several `LcApp`s in one process need: `port: 0` for dashboard/api/bridge/
  webhook then reading the real port back; distinct `session.persist_dir`,
  `database.*`, `ai.subagent.state_dir`; OTel in at most one; `channels.local`
  in none (it owns fd 0/1).
- `libreclaw-1.0.pc` has an incomplete `Requires:`; replicate `PKG_DEPS` in
  `config.mk` rather than trusting it. `liblc-1.0.a` holds only libreclaw's own
  objects -- a static link must also pull in all five bundled dep archives.
- **It drives the CLI backends `lc_provider_type_normalize()` names, and
  nothing else** -- today eight: `claude-code`, `claude-tmux`, `opencode`,
  `grok-build`, `antigravity`, `cursor`, `codex-cli` and `acp` (any program
  speaking the Agent Client Protocol over stdio). Read that function for the
  current list rather than this sentence, which said six for two releases
  after `codex-cli` and `acp` arrived. Anything else is refused: the
  function warns and returns NULL, and the entry is not used. It used to be
  rewritten to `claude-code`, so an agent configured for `openai` ran Claude
  Code holding `gpt-4o` as a model name -- under an account and a credit pool
  nobody chose. The HTTP providers belong to ai-glib and can only drive the
  agent *designer*, which needs tool calls. Hence `agent` and `tools` as
  separate flags on `ClawtProviderInfo`.
- **A name added to clawtilla's catalog and not to libreclaw is worse than one
  left out**: the client offers it, the agent is created, and it cannot run
  -- libreclaw refuses the type, so every turn fails until the config is
  fixed.
  `tests/test-model-catalog.c` pins the `agent` column to
  `lc_provider_type_normalize()` itself, so the two cannot drift.
- `lc_client_factory_matches_type()` answers "is this client that cli_type"
  beside the constructor. LcSession kept its own copy and it had drifted --
  `else return AI_IS_OPENCODE_CLIENT()` meant a grok-build session never
  matched its own client and spawned a fresh one per message, reported by
  nothing.
- It **ignores `database.path`**. The sqlite backend builds the filename from
  `session.persist_dir`, so the database is `<state_dir>/sessions/libreclaw.db`.
  `clawt_usage_database_path()` is the one spelling, used by the renderer,
  `/reset` and the usage reader.
- **`ai_cli_client_chat_sync()` cannot stream, and for years nothing else
  was used.** ai-glib emits a turn as it happens -- `AiEvent` with text,
  thinking, tool-started, tool-finished and status, translated by all ten
  providers, on `AiEventSource::event` plus the older `delta`/`tool-use`
  signals. `grep -rn ai_event_source deps/libreclaw/src/` returned *nothing*:
  produced by everything, connected by nobody. And wiring the signals up
  alone would not have helped, because `chat_sync()` collects the child's
  whole output before parsing any of it, so no event can fire until the turn
  is over. Every CLI provider implements `AiStreamable` over the same parser
  and returns the same `AiResponse`; `session_chat_blocking()` takes that
  route when steps are on and `chat_sync()` otherwise. Events arrive on the
  **worker thread** either way -- `g_task_run_in_thread()` leaves no
  thread-default, so capture the context on the main thread and marshal.
- **It runs one turn per message and never merges them.** `LcSession` holds
  its own `GQueue` and `drain_next_message()` pops a single entry, so a drain
  that hands over five messages is five turns. Anything clawtilla records about
  "the turn" is really about *a message*, and there are as many of those as
  were delivered. Assuming the agent answers a whole drain in one turn is what
  made the turn state a scalar, and it was written into a test as the
  intention.
  **The one exception is a steered message** (libreclaw 0.30.0, clawtilla
  `agents.steer`): a delivery sent with `steer: true` that libreclaw hands
  to the turn already running starts no turn of its own.  Its `TurnSetup`
  is parked (`clawt_agent_await_steer()`, skipped by
  `clawt_agent_begin_turn()`) until `chat.steered` says what happened, then
  either folded into the running turn's record or released to its own turn
  (`clawt_agent_settle_steer()`).  Never let such an entry be popped by the
  next real turn -- that is the `on_runtime_exited()` bug class again, with
  the wrong `replies` flag.  Everything else above stays true: one message
  that was *not* steered is still one turn.
- `lc_router_resolve_session_key()` keys on channel, room and sender and
  **deliberately excludes the thread**. So a routine cannot have a session of
  its own: it lands in the operator's room, sender and queue. Point routines at
  an agent that is not also a conversational surface.
- It writes one `token_usage` row per AI turn. Read it through
  `lc_database_*`, never by opening its schema. A missing database is zero, not
  an error -- and must not be opened, since opening creates it.
- **A model for one turn is a frame member, applied at the drain.**  A
  routine's `model` and `clawtilla_delegate`'s `model` ride the mailbox
  item (its `model` column) and go out as `chat.message_in`'s `model` via
  `clawt_link_deliver_full()`; libreclaw 0.28.0 applies it when the turn
  is taken off its queue and restores the previous model afterwards
  unless something changed it meanwhile.  Applied on arrival it would
  describe whichever turn ran next.  The same frame says `overrides:
  false` for a peer's message: libreclaw honoured `$OVERRIDE(...)` from
  any sender, so one agent's text could choose another's model.
- **Typing rises on `LcSession::turn-started` (the drain), never at enqueue.**
  Under agent mode one session queues several rooms, and anything armed at
  arrival describes turns that have not begun -- the daemon's per-room turn
  state arms on exactly that edge. Any new per-turn side effect in lc-app
  hangs off that signal; `CLAWTILLA_ROOM_ID` and the typing indicator both
  made this mistake at enqueue before being moved.
- **Limit failover is libreclaw's, and so is the rotation rule.** libreclaw
  sees the provider's refusal, so `LcFailover` (`ai.fallbacks`) does the
  switch and the return; clawtilla renders `model.fallbacks` and refuses a
  bad list early. "Another sign-in to the same subscription" is asked of
  `lc_failover_add_fallback()` from `clawt_config_check_fallbacks()` rather
  than restated -- two copies of a refusal is how a list clawtilla accepts
  becomes one libreclaw silently shortens. The agent reports the state as
  an `agent.failover` link frame and repeats it after every hello while it
  is away, so the daemon clears it with the link, never on a timer. A
  session id is kept per login (CLI type plus config dir): a cross-CLI
  fallback starts fresh and the primary resumes its own conversation.
- Cost comes from the provider (`ai_response_set_cost_micros()`), not the rate
  card: a CLI bills cache reads and writes, which never appear in
  `input_tokens`. `-1` means unknown, never free.

### yaml-glib

- `yaml_parser_dup_document()` with `g_autoptr`; `_get_document()` is
  transfer-none.
- No `YAML_IS_MAPPING()` -- use `yaml_node_get_node_type(n) ==
  YAML_NODE_MAPPING`. No `YAML_MAPPING()` cast -- use
  `yaml_node_get_mapping()`. No `yaml_node_get_value()` -- use
  `yaml_node_get_string()`.
- `YamlMapping` is a ref-counted **boxed** type, not a GObject.
- `yaml_node_new_mapping()` / `_new_sequence()` take their argument
  **(transfer none)** and ref it, so passing a freshly made mapping leaks the
  caller's ref. Pass NULL and let the node make its own.

### ai-glib

- **Accounts are a class datum, not a list here.** `AiCliClientClass.config_dir_env`
  names the variables an account directory sets for each CLI, and NULL means
  the CLI keys its login on `$HOME` and refuses one. `clawt_account_check()`
  asks a probe client (`ai_cli_client_supports_config_dir()`) rather than
  keeping its own table of which providers can.
- **Whether a CLI searches its own tools is not a class datum yet.** The
  tool directory (`docs/connectors.org`, "Servers with many tools") must
  not wrap a CLI that defers and searches MCP tools itself -- Claude Code
  does -- so `clawt_mcp_directory_cli_searches_tools()` answers it from a
  table, TRUE for claude-code and claude-tmux. That is the shape the
  bullet above says not to keep; the roadmap carries moving it upstream as
  `AiCliClientClass.searches_tools`. Do not add a second copy anywhere.
- **One `.mcp.json`, every CLI's dialect.** libreclaw translates the
  workspace's `.mcp.json` with `ai_mcp_config_endpoint_for()` for codex, grok
  and opencode, which never read it; before 0.27.0 those agents had none of
  clawtilla's tools. codex is never given a server's `env` -- it would sit in
  argv -- so an `mcp` integration with an environment does not reach a codex
  agent, and the session log says which.
- `AiLibresearchSearch` is the web tools' client. Its requests are async on
  purpose; render its documents with `ai_libresearch_format_*()` so both the
  tools and any client show the same thing.
- Build the designer's executor with `ai_tool_executor_new_empty()`, never
  `ai_tool_executor_new()` -- the latter silently grants `bash`, `read`,
  `write` and `edit`, and `unregister()` cannot take built-ins back.
- **Its CLI clients drop the tool list.** So an agent's session cannot be
  handed clawtilla's tools directly; the route is a real MCP server named in
  `<workspace>/.mcp.json`, which the CLI discovers the way it finds `CLAUDE.md`.
- `--system-prompt-file` and `--append-system-prompt-file` exist but are **not
  in `claude --help`'s flag list** -- only inside a description paragraph.
  Verified against 2.1.247 with a control.
- A relative `-Wl,-rpath` in a dep's `rules.mk` makes its tests load whatever
  is installed when run from a parent tree. `$ORIGIN/..`.

### libregnum (clawtilla-lrg only)

- **One yaml-glib, not two.** `liblibregnum.a` has yaml-glib merged in,
  and two copies in one process register `YamlParser` and friends twice
  -- a GType clash, not merely duplicate symbols.  The lrg link line drops
  libreclaw's yaml-glib archive (`LRG_LIBRECLAW_LIBS`) and `make
  lrg-yaml-check` refuses the build unless libregnum's yaml-glib descends
  from clawtilla's pin, because libclawt was compiled against that pin's
  headers.
- **gnu89 needs `-include stdbool.h`.** Under gnu89 `<raylib.h>` declares
  `bool` as an int-sized enum while raylib stores a one-byte `_Bool`, so
  mouse buttons read "held" for ever.  libregnum compiles itself this way
  and `LRG_CFLAGS` does the same.  The `-DLRG_HAS_*` set must match how
  the archive was built, or `<libregnum.h>` declares a different library
  from the one linked.
- **`lrg_dialog_respond()` always closes the dialog**, after emitting
  `response`, so a handler cannot keep a refused form open from there.
  `clawt_lrg_dialog()` answers the primary button itself for that reason,
  and a form that asks the daemon goes through
  `clawt_lrg_dialog_request()`.  Every "return FALSE to keep it open" had
  closed the form and lost the text until a test pressed the button.
- **There is no application object.**  The client owns a raylib loop and
  drains the GLib context once a frame (`clients/lrg/lrg-app.c`).  So
  **nothing in `clients/lrg/` may call `clawt_client_request()`**: its
  wait iterates the context from inside a frame, re-entering a widget
  tree halfway through being drawn.  `clawt_lrg_request()` is async,
  pushes the app's context around `clawt_client_request_async()` (an
  async API takes the ambient context), and has a generation guard for
  replies about a selection that has moved on.
- **An idle loop must wait inside GLib, not sleep.**  A bounded
  `g_main_context_iteration(ctx, TRUE)` with a timeout source as the
  ceiling, so a daemon event mid-wait wakes the window; a `g_usleep()`
  would make every event wait the full ceiling.
- **The theme loader is strict and atomic.**  An unknown key, role, part,
  state or effect name refuses the whole document, and the client then
  falls back to a preset -- which looks like "the palette is ignored", not
  like a bug.  `tests/test-lrgui-theme.c` loads every appearance
  combination for that reason.  Colours in theme YAML must be *quoted*:
  an unquoted `#` starts a comment.
- **Palette colours are read one by one** with `clawt_palette_color()`.
  `clawt_appearance_get_palette_css()` answers only for palettes on
  disk; `clawt_appearance_get_scheme_css()` answers for built-in ones too.
  Using the first drew Catppuccin Mocha as stock libadwaita, and only a
  test asserting the *value* of the window colour saw it.
- **`LrgLabel` draws one line.**  A wrapping paragraph is an
  `LrgMarkdownLabel` fed `clawt_lrg_markdown_escape()`d text, so a
  person's underscores are not italics and nothing they wrote becomes a
  link.  Model output goes through `clawt_lrg_markdown()`, whose links
  open http, https and file only.  LrgMarkdownLabel is a subset with no
  hard line break: the escaper's CommonMark `\` + newline was drawn as a
  backslash and the lines joined, so it makes each line a paragraph.
- **`clawt_lrg_card()` and `clawt_lrg_take()` consume the child's
  reference.**  Keep a pointer to a box you put in a card, but do not
  unref it as well -- the inline decision card did, every room with a
  question in it logged criticals from a freed container, and the
  screenshot run segfaulted once the memory was reused.
- **GLFW prefers Wayland whenever it finds a compositor.**  Unsetting
  `WAYLAND_DISPLAY` is not enough to land on Xvfb: libwayland then tries
  `wayland-0` in `XDG_RUNTIME_DIR` and finds the desktop's, so a
  "headless" run opens on the real screen.  Set
  `WAYLAND_DISPLAY=no-wayland-here` (a socket that does not exist) and
  unset `XDG_SESSION_TYPE`; GLFW then falls back to X11.
- **graylib loads images by filename** and picks the decoder from the
  extension; bytes from the daemon go through a temporary file named for
  their own magic number (`clawt_avatar_sniff_mime_type()`), from
  `clawt_lrg_image_template()`.  Three call sites each wrote
  `"XXXXXX%s"` with an extension that has no dot, and every avatar, chat
  picture and screen frame in this client failed to load -- logged by
  raylib at WARNING, drawn as initials and an empty panel, and shipped in
  0.7.0 because no fixture agent had a picture.
- **A box short of room used to overflow, not shrink.**  Before libregnum
  0.8.6 a deficit was ignored, so one long one-line label in a row (the
  header's agent description) pushed everything after it off the window,
  and a markdown label -- whose natural width is the width it was last
  given -- kept a wide transcript wide after a shrink.  0.8.6 takes the
  deficit from flexible children only, so in a row the text beside
  something fixed must be the child with a fill weight (and a one-line
  label there must ellipsize).  `/lrgui/widgets/every-page-fits` shrinks
  every page to the minimum window; `CLAWT_LRG_SELF_TEST_SIZES` does the
  same against a live fleet's data.
- **A frame must cost what is on screen, not what is loaded.**  Before
  libregnum 0.8.5 nothing was culled: a 300-message transcript was laid
  out and recorded every frame, and `LrgMarkdownLabel` re-wrapped on
  every *measure* while a box measures every child on each
  `add_child` -- quadratic on load.  Measured as 3 fps and a pegged core
  on a real fleet, and as a steady 60 fps against a scratch fleet with
  three agents, which is why it shipped.  Measure against a fleet with
  history (`CLAWT_LRG_FPS=1`); `clawt-lrg.h` refuses an older libregnum.
- **A list rebuilt per keystroke must cost what it shows.** The `/`
  completion built every match as a row with a wrapping markdown
  paragraph, from scratch on each key, and a box re-measures earlier
  children as each is added: sixty skills made a key cost 2.6 s, which
  is a hung window. Twelve one-line rows and a count of the rest: 4 ms.
  `/lrgui/widgets/typing-a-slash-stays-quick` times it.
- **A page is built between `clawt_lrg_build_begin()` and `_end()`.**  A box
  lays out and re-measures every child on each `add_child`, so the agent
  page took seconds of a core to draw until its boxes waited for the end
  (0.110.4).  Count it with `perf stat -e instructions:u`, not a clock.
- **One request per event is a request per frame on a busy fleet.**  The
  shell's lists are marked by events and fetched by one 250 ms timer
  (`refresh_soon()` in `lrg-window.c`), never per event.
- **`lrg_widget_set_max_size()` / `_set_min_size()` queue a layout on
  every call, changed or not.**  Called from a per-frame resize hook it
  re-laid out the whole window every frame; compare before setting.
- **A canvas lays out without a window.**  `lrg_widget_layout()` on a
  canvas with no GL context works, which is what `--self-test` and
  `tests/test-lrgui-*.c` rely on; drawing does not.

### htmx-glib

- `HtmxResponse` bodies are bytes (`htmx_response_set_bytes()`). A `gchar *`
  body written with `strlen()` truncates a PNG at its signature's first NUL --
  two bytes.
- `add_header()` **replaces** (right for `Content-Type`);
  `append_header()` for headers whose job is to repeat (`Set-Cookie`). Five
  cookies through the former arrive as one.
- SSE needs `soup_message_headers_set_encoding(SOUP_ENCODING_CHUNKED)` or
  libsoup takes the body length at handler return as Content-Length and
  finishes after one event. An SSE handler must return
  `htmx_response_new_streaming()`, since applying an ordinary response
  overwrites the content type.
- `HtmxSseConnection::closed` reaches the same end three ways; emit it from one
  place.
- `htmx_router_serve_static()` builds a filename from a request path -- the
  containment check is on the **canonical** path and on the separator after the
  root.

### podomation

- **A module connects when its event source starts**, not when it is
  constructed. `vm_virtmanager` opens libvirt in `pod_event_source_start()`, so
  a module only `g_object_new()`d answers every action with "not connected".
  `clawt_pod_bridge_load_module_for()` starts the source and treats a failure
  to start as a failure to load.
- The two modules disagree on the property name: `container` calls it
  `connection-uri`, `vm_virtmanager` calls it `uri`. Check both.
- A handler's arguments arrive as a **positional tuple** from the DSL, padded
  with empty strings, and as `a{sv}` from C. Read both marshallings, and drop
  the padding rather than storing it. The distrobox module read one, so
  `computer.type: distrobox` had never worked at all.
- `PodModule::activate` refuses by default -- override it for a module whose
  daemon is already running.
- The DSL lexer cannot parse a dot in an event name, and every shipped event is
  named `on_something`.
- libvirt's `virEventRemoveHandleFunc` must not call the `ff` callback inline;
  doing so deadlocks the whole process. Fixed upstream by deferring to an idle.
- `lookup_domain()` tries the name then the same string as a UUID, so an absent
  domain logs two errors. Ask `list_domains` first.
- Never sleep uninterruptibly on a thread something has to join -- poll the
  cancellable's fd.
- **Two of the container module's answers are empty by construction.**
  `inspect` never fills `status`, and `logs` parses podman's multiplexed log
  stream as JSON and returns no text. Whether a container runs is the
  `list` action (podman's listing without `all`), compared on `ids` --
  its `names` reads an array as a string and is always empty. The roadmap
  carries the fix upstream.
- A container computer runs `sleep infinity` unless given a command. A
  service in one (the broker's containers) must name the image's own.
- **The bacon module needs a program, not only its `.so`.** The daemon has
  threads, and a shell forked from one can wait for ever on a lock another
  thread held, so libbacon runs a command substitution, a subshell or a
  compound pipeline part in the `bacon` program beside the module, and
  refuses one built from another bacon. Whatever copies the modules
  directory copies `bacon` with it (`make install` does).
- Rootless podman under pasta maps `host.containers.internal` to the
  machine's *external* address, not its loopback: a service published on
  127.0.0.1 is unreachable from a sibling container. Share a unix socket
  in a bind instead.

### sqlite

- **`CREATE TABLE IF NOT EXISTS` does nothing to a file that already has the
  table**, so a column added later reaches new databases only. Every mailbox
  in a live fleet then fails its first read and is *quarantined as corrupt* --
  a fleet's queued work moved aside on upgrade. `apply_schema()` is the one
  place both open paths go through; ask `PRAGMA table_info` rather than
  ignoring a failed `ALTER`, which cannot tell an existing column from an
  unwritable file.
- `sqlite3_close_v2()`, not `sqlite3_close()`. The plain form refuses with
  `SQLITE_BUSY` and leaves the connection allocated.
- `sqlite3_open()` leaves a usable handle **even when it fails**. Close it
  before reopening into the same pointer.
- `sqlite3_shutdown()` may be called by a test binary's `main()`; never by a
  library.
- An **FTS5 query is syntax, not a search string**. A stray `"`, a bare `NOT`
  or an unbalanced `(` is a parse error, and a failed search reports no matches
  rather than an error -- indistinguishable from an empty store. Quote it as a
  phrase literal. Joining an FTS5 table also brings a second `id` into scope,
  so an unqualified column list silently returns nothing.

## Computers

### An agent's own tools run on the host; only exec enters the computer

A container or VM agent's `bash`, `read` and `write` run on the **host**. Only
`clawtilla_computer_exec` enters the machine. So a path handed to an agent
needs the host spelling if it is to be read and the guest spelling if it is a
shell argument -- `clawt_computer_describe_mounts()` states both, from one
function.

`computer_exec` takes a **command, not a shell line**: both backends
`g_shell_quote()` each argument, so `>`, `|`, `&&`, `;`, `*` and `$VAR` would
arrive as literal text. The failure was the bad kind -- `echo hi >
/dev/console` exited 0 and printed `hi > /dev/console` to stdout -- so
`clawt_command_shell_syntax_refusal()` now refuses such a line, naming the
construct and `bash -c`. It reads the **raw string**, before
`g_shell_parse_argv()` removes the quotes: after lexing, `grep 'a|b' f` and
`a | b` are the same argv and quoting is the only thing that said which was
meant. Globs are deliberately not refused -- an unquoted `*.log` reaches the
program unchanged, which is sometimes the point. The check runs on the tool
and on `computer.exec`'s **string** form only; a client that sends an `argv`
already means every word literally.

### A confined agent's file tools are commands, and their scripts have no slash

`computer.confine_tools` (VENTURE #431) takes the CLI's own shell and file
tools away -- by the CLI's flags, through libreclaw `ai.confine_tools` and
ai-glib `confine-tools` -- and gives the agent
`clawtilla_computer_read/_write/_edit/_glob/_grep`
(`src/computer/clawt-computer-files.c`). Each is `sh -c SCRIPT sh ARG...`
run by the backend, so it gets exec's confinement, mounts and `deny_paths`
by the same code; write and edit send the contents through
`clawt_computer_exec_input()` (stdin), never argv. Three rules:

- **No `/` in a script.** The host backend's argument scan reads any word
  with a slash as a path to check, and the script is a word; a path goes
  in as a positional argument, where the scan checks it. A glob pattern is
  made absolute under its directory for the same reason.
- **A backend without `exec_input` refuses**, never runs the write with an
  empty stdin (that truncates the file and reports success). distrobox has
  none and cannot be confined anyway.
- **One refusal function.** `clawt_agent_confine_tools_refusal()` decides
  the shadow, `agent.set`'s refusal and the clients' disabled switch; the
  CLI half is asked of ai-glib (`ai_cli_client_can_confine_tools()`),
  cached per CLI.

### A virtual display is a host computer with a screen

`computer.type: display` (`ClawtDisplayComputer`) wraps a `ClawtHostComputer`
built by the factory's `build_host()` -- the same two grants, the same
confinement -- and a `ClawtDisplayServer` (gowl, Xvnc or Xvfb). Do not give it
a second confinement path: commands go through the host computer, apps
through `clawt_display_server_launch()` with the host's sandbox. Every child
that must die with the daemon is forked by `clawt_display_spawn_lasting()`
(the browser's Xvfb included): `PR_SET_PDEATHSIG` follows the forking
*thread*, and a tool call's thread ends with the call. The agent's display
actions are one function, `clawt_display_computer_perform()`, behind both the
`clawtilla_display_*` tools and `computer.act`; the grants and the takeover
are checked by each caller before it. A server binary is chosen by running it
(`clawt_display_resolve()`), never by taking the first on PATH.

### Lifecycle

- A missing vfunc must **not** answer TRUE. `clawt_computer_teardown()` and
  `_stop()` refuse by default, naming the type; a backend with nothing to
  destroy says so itself. `CALL_OR_TRUE` reported a VM as removed while the
  domain and its disk stayed on disk.
- Stopping a container **destroys** it unless `computer.container.keep`
  (default true). The daemon refuses without an explicit `remove` and both
  clients warn first.
- `clawt_computer_type_has_machine()` says which types have a machine to
  start and stop. A client answering from a list of its own would offer Stop
  on a backend added later.
- **A removal is written down before the agent leaves the file.**
  `clawt_daemon_teardown_record()` (`src/core/daemon-teardown.c`) comes
  before the config entry goes, in every path that then destroys a machine
  or files; `_computer_done()` and `_files_done()` strike off what went, and
  the next start finishes the rest. It refuses on anything a current agent
  has, and a failure to ask keeps the record (VENTURE #1014).
- **A tree an agent filled is walked on nobody's time.** How deep and how
  full it is is the agent's choice, so a removal goes to the remover's
  thread (`clawt_store_writer_push_removal()`), never the store writer's
  or the loop's, and a walk goes through `clawt_walk()`, which stops at 64
  levels instead of climbing back, with a count of entries of its own. A
  test that needs a removal finished calls
  `clawt_store_writer_flush_removals()` (VENTURE #1030).
- **A machine has one user at a time.** `clawt_daemon_computer_down_then()`
  is how anything on the loop takes a machine down, and it takes the
  machine in `machines_busy` until it is: a start is refused or kept
  (`clawt_daemon_start_agent_background()`), a second verb waits its turn.
  Ask `clawt_daemon_machine_check_free()` before touching a machine, and
  `clawt_daemon_shared_in_use()` -- not RUNNING -- before taking a shared
  one from the others (VENTURE #1014).
- Never decide there is nothing to build from state clawtilla remembers. A
  libvirt domain and a qcow2 belong to something else and can be deleted
  without telling us -- ask the hypervisor; provisioning is idempotent.
- `podman` 404 for a container that is not there is **stopped**, not a failure.
- podman's `--volume` is `src:dst[:options]` with the options **comma**-
  separated, and a fourth colon-separated field is refused outright rather
  than misread. distrobox passes the argument through unchanged, so
  `src:dst:ro:z` failed the whole box -- and the exchange root is read-only
  *and* shared-relabelled on every computer that shares host paths, which made
  it every distrobox agent with a default configuration. The test that should
  have caught it asserted `:ro` and `:z` on two *separate* mounts.
- A timeout that kills the child has not necessarily ended the wait.
  `g_subprocess_communicate_*()` finishes when the child has exited **and**
  stdout and stderr have hit EOF, and a grandchild inherits those pipes -- so
  `x &` kept the host backend waiting for the grandchild after the deadline
  had fired and the child was dead. Cancel the read as well as killing the
  process.
- `CLAWT_COMPUTER_MAX_OUTPUT_BYTES` is declared once beside
  `clawt_computer_truncate_output()`. Four backends each had their own
  `#define` and applied it by hand, and two had drifted from the *claim*
  rather than the number: distrobox capped neither stream and vm capped only
  stdout, while `docs/computers.org` said both on all of them.
- A `relabel` is work podman does at every start: it walks every file under
  the source with `lsetxattr`, and rootless podman cannot relabel files it
  does not own -- so a mount of a system path fails the whole start as a
  libpod 500 naming a syscall and a container id.
  `clawt_mount_list_check_relabel()` refuses it up front on the container
  and distrobox backends, naming the mount and `relabel: none`. It reads
  only the source's own owner; a foreign-owned file deeper in an owned tree
  is still podman's to report. And `relabel: none` on SELinux means visible
  but unreadable inside -- for system content, mount a copy the daemon's
  user owns, or use the agent's host-side tools.
  It also runs in `clawt_daemon_mount_from_payload()`, so **both** add verbs
  refuse it rather than saving it and reporting "takes effect at the next
  start" for something that will never start.
- **A computer is derived from the config, so it goes stale like one.** It is
  built at the agent's first start and kept afterwards -- and it was kept for
  the life of the daemon, so a corrected `clawtilla.yaml`, a `config reload`
  and an `agent mount list` all agreeing meant nothing: every later start
  reused the object built before the edit and reproduced its refusal.
  `agent restart` did not help; only restarting the daemon did.
  `clawt_agent_revalidate()` marks it stale and the next start rebuilds it --
  but **not while the machine is running**, because starting a computer
  provisions it and provisioning a container replaces it, which would turn a
  restart after any `agent set` into destroying whatever the agent installed.

- **`computer.start: on_first_use` is enforced at one door.**
  `clawt_computer_exec()` calls `clawt_computer_ensure_started()`, which
  starts a lazy machine once per wave of concurrent first uses (a mutex,
  a condition and a generation, not a flag); the async path starts it
  through `clawt_computer_lifecycle_async()` with
  `CLAWT_COMPUTER_LIFECYCLE_FIRST_USE` first. Agent start skips the start
  only when the computer says so -- read
  `clawt_computer_get_start_on_first_use()`, never the config, because
  `clawt_computer_factory_refresh()` is what decides it for the type.
- **What a kept computer can take in place is retaken at every start.**
  `clawt_computer_factory_refresh()` rereads the start mode, the podman
  limits and the ssh wake command into an existing computer, so a change
  to any of them does not wait for a rebuild. Container limits go to
  podman as `podman update` after an inspect, only for what differs:
  podomation's create carries no limits, and distrobox takes each one as
  a single `--additional-flags` word.
- **A program the operator names runs in its own process group.**
  `clawt_run_argv_bounded()` kills the *group* at the deadline and when
  the program itself exits; killing only the child left a provider CLI it
  started holding the pipes, and the wait with them. Its deadline is a
  millisecond timeout -- `g_timeout_source_new_seconds()` fired most of a
  second early.

### VMs -- what a guest needs before it is reachable

Each of these on its own produces a VM that boots and admits nobody, which
looks exactly like a VM that failed to boot.

| Needs | Because |
|---|---|
| a disk image | no disk = black console, `Connection reset by peer` on ssh, and a "running" VM in virt-manager |
| a cloud-init seed labelled **`cidata`** | the label is the only thing cloud-init looks for |
| an SSH port chosen on the host and written into the domain XML | a port picked fresh each start leaves the daemon dialling nothing |
| `<portForward>` with `<backend type='passt'/>` | not supported for SLIRP -- the domain is *rejected*, never silently unforwarded |
| a `<video>` device (`virtio`) | with none the guest has no `/dev/dri`, GDM starts nothing, and the serial console is the only console |
| `<cpu mode='host-passthrough'/>` | libvirt's default `qemu64` is x86-64-v1; CentOS Stream 10 panics with `CPU does not support x86-64-v2` |
| an `<emulator>` path | libvirt resolves it from the **session daemon's** PATH, so another package manager ahead of `/usr/bin` gets a binary SELinux refuses to entrypoint |
| a UUID derived from the domain name | libvirt invents one per define and then refuses the name under a different one |

`clawt_vm_emulator_path()` searches `/usr/bin` then PATH and returns **NULL**
when nothing is found, leaving each backend as it was. Naming a path that does
not exist turns a working default into a domain libvirt refuses to define.

Other VM facts:

- `g_subprocess_newv()` succeeding does not mean qemu is running -- it rejects
  its own command line milliseconds later and writes why to a stderr nobody
  reads. Wait for the QMP socket and report qemu's own message.
- A shutdown is a **request**. A hung guest ignores it for ever; wait 30
  seconds then destroy.
- `qemu-img` refuses an image a running guest holds, and **unknown is not
  different** -- reading that as "the base changed" once deleted a running VM's
  disk. `vm_provision()` skips the overlay and seed entirely for a running
  domain.
- A qcow2 overlay pins its base, so changing `computer.vm.image` must rebuild
  it -- loudly, moving the old overlay aside rather than unlinking it.
- `computer.vm.resolution` reaches the virtio GPU as its preferred mode and is
  one of the few VM settings that does **not** need a rebuild.
- A **virtiofs tag is not a path and has 36 bytes.** qemu refuses the device,
  so the domain will not start. `clawt_mount_tag()` is the one spelling, used
  by both the domain XML and the guest's fstab, and always appends a hash.
- `<idmap>` on a `<filesystem>` is a trap: libvirt accepts and stores it, then
  virtiofsd's sandbox cannot set it up (`newuidmap: write to uid_map failed`)
  and **the domain fails to start**. Defining is not starting.
- An unprivileged libvirt session maps the **guest's root** to the host user;
  every other guest id lands in that user's subuid range. So `ssh_user`
  defaults to `root` -- a non-root guest account cannot write to a share or
  read its own workspace. GDM refuses to log root in, so a desktop VM gets a
  second account for the screen, and that account still cannot write to a
  share. Recorded in `docs/computers.org#vm-share-ownership`.
- A share added to an agent **after** its guest booted never arrives: the
  fstab is written by cloud-init at first boot, and hot-plugging gives the
  guest a tag and nothing else. Warned, matched on the tag, and the remedy is
  a rebuild.

### cloud-init

- **It reads its seed once, at first boot.** The login, the desktop, the
  flavour and the package list are fixed for the life of an overlay;
  `computer.rebuild` is the answer, and it is refused while the agent runs.
  cpus, memory and disk size are *not* in the seed and apply at the next boot.
- A `users:` entry **skips an account that already exists** -- and root always
  exists. The top-level `ssh_authorized_keys` is written by a different module
  and does reach root. Neither covers both cases, so the key is emitted twice
  on purpose.
- Cloud-config has **one** top-level `packages:` key. Two would be a duplicate
  YAML resolves by keeping the last, so `computer.vm.packages` is folded into
  the desktop's list when there is a desktop and given a block of its own when
  there is not -- never both.
- **A package it cannot find fails the whole install**, which on a desktop
  guest takes the desktop with it. `gnome-terminal` is absent from CentOS
  Stream 10 (replaced by Ptyxis) and cost an entire desktop. Check every name
  against the distribution's own metadata; EL is not Fedora minus things.
- It picks the package manager and **nothing else**. Names, service units and
  file paths are per family and live in the flavour table: `gdm` vs `gdm3`;
  `python3-gobject` vs `python3-gi`; `dconf`/`glib-compile-schemas` are
  `dconf-cli`/`libglib2.0-bin` on Debian; three spellings of the autologin file
  (`/etc/gdm/custom.conf`, `/etc/gdm3/daemon.conf`, `/etc/gdm3/custom.conf`);
  `firefox` vs `firefox-esr`. Arch needs `package_upgrade` as well as
  `package_update`, and only its `cloudimg` qcow2 has cloud-init at all.
- Match a family on `arch-linux`/`archlinux`, never the substring `arch`.
  Ubuntu's images name only the release adjective, never "ubuntu".
- `runcmd` runs without `set -e` and cannot say which step failed. The guest
  desktop install is one script that writes its result to
  `/var/lib/clawtilla/desktop-install.status`, and checks `gnome-shell` and the
  family's display-manager unit exist before writing `ok`.

### Guest desktops

- A cloud image has no display manager, compositor or graphical target -- the
  seed **builds** one. Four things each break it alone: the extension enabled
  through a dconf system default (`gnome-extensions enable` needs a session);
  consent pre-acknowledged; the lock screen disabled; automation switched on
  from a systemd user unit. `X-GNOME-Autostart-Phase` now *stops* an autostart
  entry running, which silently disabled automation entirely.
- Only Fedora's `gnome-shell` ships
  `/usr/share/gnome-shell/extensions`, and `ln` will not create a parent. A
  dangling symlink enumerates as a symlink and GNOME Shell skips it in silence,
  while GDBus still answers `Peer.Ping` -- so the guest looks perfect and every
  real call fails with "DBus object has no attribute".
- `focused: true` is the **window manager's** focus, not the keyboard's. The
  Activities overview takes the keyboard without changing window focus, and is
  open at login. There is no dconf key to disable it.
- An agent given a screen and a pointer will estimate the coordinate and miss.
  `tesseract <file> - tsv` gives a bounding box per word; the packages are per
  family and language data is always separate. Not on Enterprise Linux -- it is
  in EPEL, which a cloud image does not enable.
- **A share is not a road out of the guest's session.** An unprivileged
  libvirt session maps the guest's *root* to the host user, so the desktop
  account -- which GDM forces to be somebody else -- cannot enter a 0700
  workspace to write, and what it does write lands 0600 under a subuid the
  host cannot read. `docs/computers.org#vm-share-ownership` said exactly
  that, and the live screen was routed through the share anyway: every grab
  came back `Permission denied` on `frame.png.tmp-*`, which reads as the
  compositor being broken. Bytes leave a guest session over the login that
  owns them.
- **cloud-init reads its seed once, so deleting a rule from the seed reaches
  new guests only.** A tmpfiles rule is worse than most, because its whole
  purpose is to be reapplied at every boot. clawtilla wrote that file and
  named it after itself, so clawtilla takes it back -- the `.mcp.json`
  discipline, applied inside a guest. Telling somebody to rebuild a VM to
  undo a link we put there is not a remedy.
- `clawtilla-desktop-run` starts a GUI application inside the session
  (`systemd-run --user` as the session's account). Without it an agent works
  out `DISPLAY=:0 firefox`, which succeeds onto Xwayland instead of the Wayland
  session, and the symptoms surface far away.
- The MCP relay filters `tools/list` and refuses `tools/call` -- it is the only
  place `allow_input` is enforced for a guest desktop, since gnome-desktop-mcp
  offers every tool it has to whoever connects. The `.mcp.json` entry names the
  clawtilla CLI, not ssh, because the guest's port is chosen after the
  workspace files are written.

### Browser sessions

- **A candidate binary is not the binary you checked.** The first live
  run found a distribution gsurf 0.4.4 on PATH ahead of the 0.5.10 build
  `make GSURF=1` had accepted, and an old gsurf has no `control.name` --
  so it opened a window and the socket never appeared, reported as
  "did not answer within 20 seconds". `clawt_browser_resolve_gsurf()`
  reads each candidate's `--version` and puts the checked build before
  PATH.
- **`-nolisten unix-abstract` is a private-`/tmp` trap.** X is then
  reachable only through `/tmp/.X11-unix`, which a daemon with
  PrivateTmp or a sandbox does not share with the child it starts.
- **Into a box, bind the socket -- never the directory it lives in.**
  `/tmp/.X11-unix` holds the operator's own X server; gowl's runtime
  directory holds `gowl.sock`, whose `spawn` runs outside the box (0.51.4
  security review). And anything the unconfined daemon writes by name --
  logs, configs -- lives outside every box's writable grant, or is opened
  `O_NOFOLLOW`: a box's state directory is the agent's to plant links in.
- **An environment built from two lists needs one winner.**
  `clawt_build_child_environment()` wrote an allowlisted name and the
  same name from the extras, and getenv() returns the first -- so an
  agent's `env:` could never override `XDG_CONFIG_HOME`, and nothing
  said so. Extras replace now; `tests/test-browser.c` asserts one copy.
- **The browser is outside the agent's box and its gate.** What an agent
  may open is `clawt_browser_open_refusal()`, and the page the session is
  on is `clawt_browser_page_refusal()`, asked before and after everything
  an agent does with it: `browser_job_run()` for the tools, `job_allowed()`
  for `clawtilla browser` in an agent's shell.  A new door calls both.
- **Never `pkill gsurf`.** The person runs gsurf as their browser. Stop
  a test's processes by pid, or through the daemon.
- **A secret is filled, never handed over.** `clawtilla_secret_ref` gives
  the agent a one-use reference bound to it and its conversation;
  `clawtilla_browser_fill_secret` resolves the value on the worker and
  gsurf types it (`page.fill_secret`). Nothing the agent, a client, an
  event or a log sees may carry the value -- `tests/test-browser.c`
  asserts it negatively, so a new message about a fill needs adding to
  that scan, not just to the code. The hold on screenshots and scripts
  is lifted only on gsurf's word (`page.secret_hold` false); anything
  else keeps it on.

### Host confinement

- Never silently downgrade confinement. A missing `bwrap` is a SHADOW agent
  with a reason, never an unconfined one.
- `clawt_remove_tree()` takes the root it must stay inside and checks the
  **canonical** path, per child, against that same root.
- An agent's own process is confined by `runtime.confine: bwrap`
  (`clawt_agent_confine_build()` builds the box, `ClawtProcessRuntime`
  wraps libreclaw in it). Only a process runtime can be; embedded with
  bwrap is a shadow, and `agent.set` refuses the pair where it arrives.
- **bwrap forwards no signals.** SIGTERM to bwrap kills it and
  `--die-with-parent` SIGKILLs the payload, so a stop aimed at the pid
  GSubprocess knows skipped libreclaw's clean shutdown, and an interrupt
  walking the tree below bwrap killed libreclaw itself. Signal the first
  non-bwrap descendant; `process_runtime_get_pid()` reports it.
- **A bwrap box owns `TMPDIR`, `HOME` and `XDG_*`**
  (`clawt_sandbox_wrap_environment()`). An agent's `env:` replaces
  allowlisted names, so without this it could aim temporary files at a
  writable bind and out of the box.
- **A bind protects a path, not an inode.** `clawt_sandbox_check_links()`
  refuses a read-only file bind or a denied file with a second hard link
  before anything is spawned; call it wherever `wrap_argv()` is.
- **The network is the namespace, not the proxy variable.**
  `runtime.network: gated` puts the box in `--unshare-net` and the only
  route out is a unix socket per agent (`<state_dir>/egress/gate/<id>.sock`)
  that `clawtilla-relay` bridges to 127.0.0.1:3128 inside; `HTTPS_PROXY` is
  a convenience. So gated without bwrap is a SHADOW, never an agent on the
  open network. The relay sits between bwrap and libreclaw, so the payload
  lookup skips it by its `comm` (`clawtilla-relay`, exactly fifteen bytes).
  The gate and broker are made at the first gated start, never at daemon
  start.
- **Judge the address, after resolution, every one of them.**
  `clawt_egress_decide()` refuses a name if *any* answer is private, and
  the gate re-checks the address the socket reached. IPv6 forms that carry
  an IPv4 address (mapped, compatible, NAT64, 6to4) are judged by it.
  `clawt_net_address_classify()` is the one table.
- **A brokered key must not be on disk inside the box.** The credentials
  directory is under the agent's state dir, which the box binds rw; render
  skips a key `clawt_egress_broker_plan()` brokers. A CLI is assumed *not*
  to read a base-URL variable unless the broker's table says it does.
- **A shared network namespace shares the abstract socket namespace.**
  A networked box reached every `@`-socket on the host -- an X server
  trusting the local user among them. `clawt_sandbox_enter()` (Landlock
  scope) must run in the child setup of whatever spawns `wrap_argv()`'s
  output, after `wrap_argv()`.
- **The kernel's keyrings have no namespace.** Every bwrap box gets a
  system call filter (`filter_native`/`filter_compat` in
  `clawt-sandbox.c`): the key calls, AF_ALG and io_uring, in the 32-bit
  tables too. `wrap_argv()` tells bwrap to read it from a descriptor that
  `clawt_sandbox_enter()` makes in the child, so a spawner that forgets the
  child setup gets no box rather than one without the filter.
- **A connector's relay runs in the box, so its credential has to be
  there -- and a file bind is frozen.** The CLI starts `clawtilla connector
  relay` from `.mcp.json`, inside the box; nothing used to bind
  `secrets.dir` in, and every credentialed connector failed for every
  confined agent since `runtime.confine` was added.
  `clawt_agent_confine_connector_paths()` is the one list
  (granted connectors only, from `clawt_integration_resolve_for_agent()`).
  It binds each connector's *directory* (`secrets.dir/connectors/<name>/`),
  never the file: the daemon writes credentials by rename, and a bind of
  the file kept showing the inode the box started with, so the first
  renewal was invisible inside. An agent's relay never reads the
  fleet's clawtilla.yaml -- every other agent is in it -- but a
  `relay.yaml` with its own connectors (`clawt_config_dup_relay_yaml()`),
  as old as the last render, hence `clawt_connector_find_token_file()`. A
  key a relay starts to read is added there. Under `gated` the relay goes out
  through the gate (`CLAWT_EGRESS_PROXY_ENV`), never around it.
- **A box never binds the live CLI login, and a file the agent writes adds
  nothing to its box.** Each confined agent has its own login under
  `<state_dir>/logins/<id>/` -- never under its state directory, which it
  could replace with a link -- and `ClawtLoginSync` carries tokens back,
  members by name, same account only (`clawt-agent-login.c`). A new file a
  CLI needs is a row in its layout table. `.mcp.json` servers clawtilla
  writes are recomputed from the configuration; the agent's own may name
  only what is granted already. And a path *anybody* named is judged by
  who can move it: `grant_mode()` leaves out one that goes through a link
  the agent can write.
- **What a CLI is started from is not where the agent's computer writes.**
  By default an agent's workspace *is* its state directory, so a container
  has both mounted writable. `<state_dir>/launch/<id>/`
  (`clawt-agent-launch.c`) is in no computer: a `computer.confine_tools`
  agent's `config.yaml`, `claude-settings.json` and `mcp.json`
  (`ai.mcp_config`, clawtilla's servers alone) are there, and every
  agent's `relay.yaml`. Ask `clawt_agent_launch_*_path()`, never build the
  path. A libreclaw without `ai.mcp_config` is refused for such an agent
  (`clawt_agent_launch_check_libreclaw()`), never started.
- **What the daemon keeps for an agent by its id is one table.**
  `clawt_daemon_dup_agent_kept_path()`: rename, purge and forget walk it. A
  new place is a row there, or the next agent of that name inherits it.
- **A protection with no failing check is not tested.** Adding one to
  `clawt_sandbox_wrap_argv()` means a `ClawtSandboxMutation` flag, a
  probe check, and a row in `tests/test-sandbox-probe.c`'s table.

## Daemon, IPC and Clients

### An IPC handler must not wait on the network -- nor may daemon start

Every handler runs on the daemon's main context while the client blocks.
`model.list` asked five provider APIs, so pressing + appeared to hang; the
daemon warmed that cache in `clawt_daemon_start()`, which made `make test`
reach the network from every fixture. Anything that leaves the machine happens
when a client asks, from a cache warmed asynchronously.

`clawt_ipc_server_defer()` claims the right to answer later;
`clawt_ipc_pending_respond()` sends the frame when the work finishes. The token
holds a reference to the client, so a connection closing mid-flight is still
there to be answered into.

Moving blocking work to an idle fixes **when** it runs, not **where it waits**
-- an idle that calls a blocking start still holds the loop. The wait has to
leave the thread. `clawt_computer_lifecycle_async()` and
`clawt_computer_exec_async()` are the library's one implementation of that;
two would differ exactly once.

The test that proves it asserts on an **unrelated timer still being
dispatched**. A test phrased in terms of the operation cannot tell the two
versions apart.

### Processes

- `prctl(PR_SET_PDEATHSIG, SIGTERM)` in the child's setup function is the only
  thing that survives SIGKILL of the daemon. Without it, agents reparent to
  init still holding ports, session directories and databases, and the next
  daemon starts a second copy alongside each.
- A stop that only sends a signal is not a stop. `agent.restart` found the
  runtime claiming stopped while the child still held the ports, and spawned a
  second libreclaw against the same config. Wait, **iterating the context** the
  exit will arrive on -- the runtime holds that context, since asking for the
  thread-default from the stop's own stack is a different loop.
- `g_subprocess_get_identifier()` returns NULL once reaped, so "pid 0 did not
  stop" means it had already exited. `g_subprocess_get_if_exited()` may only be
  called after the wait returns; read your own flag. `force_exit()` sends
  SIGKILL but reaps nothing, and `kill(pid, 0)` succeeds on a zombie.
- The daemon takes a `flock` on `<state_dir>/daemon.lock` before reading or
  writing anything in there. A **connect probe** answers "did anything reply
  just now", which a busy daemon fails -- and being wrong in the permissive
  direction is an action: it unlinked a live socket and deleted four messages
  of a real conversation. The transcript is a projection; `events/*.ndjson` is
  the record.

### The wire

- **A JsonNode can hold the object *type* and no object.**
  `json_node_new(JSON_NODE_OBJECT)` answers `JSON_NODE_HOLDS_OBJECT()` with
  TRUE and `json_node_get_object()` with NULL, so a type check is not a
  pointer check. Every payload-less reply -- eleven handlers, `agent.start`
  among them -- arrived as one, and the reader `clawt_window_request()` runs
  on *every* reply got a json-glib CRITICAL and its fallback. An empty reply
  is an **empty object**.
- **A duplicate JSON member is silent and the last one wins.** Count members as
  well as braces. And a member in the wrong object is still valid JSON --
  `json_builder_set_member_name()` puts it wherever the builder currently is.
- A client that has just connected is told things twice (history plus replay).
  Deduplicate on the message id.
- An async reader must **re-arm before it dispatches**, and deliver events from
  an idle, or a handler that issues its own request blocks until it times out.
- A subscription is an **intent**, not a request: record it before the frame is
  sent, or a client that subscribed while the socket was down reconnects
  perfectly and receives nothing for ever.
- `resumed: false` means the cursor fell off the replay ring; the client must
  re-read rather than carry a hole.
- Replayed events are not counted as unread -- they keep their timestamps, so
  one comparison against the connect time settles it.
- **An event that fires only on arrival cannot maintain a count.**
  `decision.asked` was published and settling one published nothing, so every
  client's badge could only go up: a second window, the CLI or the venture
  bridge answering left the others drawing an inbox that was already empty --
  and a count that is merely too high reads as work nobody has got to, so
  nothing looked wrong. Publish both ends, or do not let a client cache the
  number.
- An event that cannot say **where** it happened is not enough. `message` is
  published from `clawt_mailbox_router_send()`, the only place that knows the
  room; anything published before routing is guessing.
- A refresh that iterates the main context can re-enter, because events are
  delivered from an idle. Every view that rebuilds a list goes through
  `refresh_enter()` / `refresh_repeat()`.
- **A synchronous request iterates the main context too**, so a click can start
  a newer request inside an older one's wait, and the older reply resumes
  *last*. State a reply writes back must be guarded: take the answer first,
  then compare a generation before touching the view — `show_flow_room()` and
  `clawt_gtk_load_history()` both do. The chat once came back filtered on
  another agent's room from exactly this, silently, until the client
  restarted — with the unread badge counting the messages the pane refused.
- An IPv6 address has no last colon to split on. Use the bracket form; accept a
  bare IPv6 address with no port because it parses whole. Names are refused
  rather than resolved, and port 0 is refused.
- A convenience listener (the tailnet address) must not take daemon start down
  with it: a bind failure there is a warning, an address somebody named is an
  error. Announce what was bound, not what was requested. The address comes
  from `getifaddrs()`, never from running `tailscale ip` -- and 100.64.0.0/10
  is not an octet boundary.

### Orchestration

- **An AI CLI cannot end a turn without writing something**, so a peer message
  answered itself for ever: whatever the model wrote at the end was routed
  back, and "reply only if you have something to say" was advice no agent
  could take. A message carries `invites_reply`; an agent's own reply clears
  it, and a turn started by a cleared one sends nothing. One deliberate
  message earns one answer. The preamble says which of the two the agent is
  holding, because a rule the agent cannot see is a rule it will violate --
  and it names `clawtilla_message_agent` as the way to reach them anyway.
  `max_hops` stays as the backstop for chains of deliberate calls.
- **A drain hands over everything queued at once**, so a per-turn decision
  taken from the last item is taken from the wrong one. Accumulate: a
  question followed by an acknowledgement must still be answerable.
- **The one deliberate exception to one-delivery-one-turn is the merge.**
  Results (peer answers, settle notices) waiting in one room are handed
  over as one sectioned item, and `clawt_agent_deliver_merged()` is the
  only place several deliveries' turn state is folded into one entry --
  deepest depth, replies TRUE if any, task only when all agree, any peer
  origin. A person's message, a question, a one-way notice, a mention
  room and a per-turn model are never merged. Anything new that decides
  per delivery must decide per *part* there too.
- **A merge can only fold what is still in the mailbox**, and a connected
  agent takes every delivery at its socket -- so for its first version the
  merge folded nothing in production, and the test that proved it used an
  agent with no link, which is exactly the case that hid it. Results for a
  room whose turn is running are now *held* (`result_is_held()`) and drained
  on that room's falling edge and on every turn settle. A test of a queue
  behaviour has to give the agent a link and a turn, or it is testing the
  stopped-agent path.
- **A consultation is per turn, like the hop depth.** The flag rides the
  mailbox item (`consult` column) into `TurnSetup`; the gate
  (`clawt_mcp_tools_consult_withholds()`) is read by the tool list, the
  call (`policy_mode()`) and the CLI's `policy.check` hook alike. Only the
  *question* carries it: the answer is marked `CLAWT_CONSULT_ANSWERED` for
  the clients and never reaches an item, or answering a consultation would
  make the asker's next turn one. A finished turn withholds nothing, so
  `TOOLS.org` does not depend on what the last turn was. And a
  consultation is never marked outward (`mark_turn_records()` skips
  it): nothing that acts was reachable, so a mark there is the
  agent-wide fold speaking for another turn.
- **A group room counts in rounds, and a tree counts in requests.** A
  round starts at a message from a person, a routine or a trigger
  (depth 0); the thread of replies rides on the message and the stored
  mailbox item, and the router continues it from the delivery that
  started the replier's turn -- never from the model. A mention of a
  member already in its thread, or past `rooms.max_chain`, is recorded
  and not delivered, *with the reason on the message*. The tree budget
  is per root task (`orchestration.tree_message_budget`), counts
  deliberate messages once per call, never counts an answer, and renews
  in `on_task_changed()` *before* the settle notice -- that order is what
  keeps a delegator's owed follow-up from being refused. Both keep
  `max_hops` as the backstop; neither is a scalar.
- **"It said ACK" is not "it did not say".** The acknowledgement check
  (`orchestration.ack_check_model`) skips a wake only on a bare ACK; a
  timeout, a failure and a garbled reply are a third verdict, logged as
  such, and route the answer like NEEDS. An unstreamed turn is no
  evidence, not zero tool calls.
- **A turn is not one message.** The hop depth is dropped at the start of a
  turn no delivery preceded, not after a reply -- a chief that answers its
  operator *and* delegates in one turn sent the second message at depth 1, and
  two agents could sign off at each other for ever. Every field describing
  that turn (depth, origin, whether it replies) arms the same "a delivery set
  this up" flag: one that does not is silently discarded by the next
  `clawt_agent_begin_turn()`.
- An ordinary reply goes back to the room the delegation arrived in.
  `clawtilla_message_user` is **refused** during a peer-started turn: a
  redirect delivers a message written for the operator to somebody else. A
  tool's description is part of its behaviour -- one sentence in
  `clawtilla_message_user`'s sent every agent in a chain into the operator's
  chat.
- A limit needs a test that **reaches** it. `max_hops` could not fire on the
  path where it matters, and `orchestration.task_budget_usd` was checked on
  every message while `record_spend()` was called by nothing outside a test.
- An agent's mailbox is empty while it is running -- delivery acknowledges at
  the socket. Anywhere an empty result could read as an answer, say why it is
  empty.
- **State describing a process must be cleared when the process ends, all of
  it.** `on_runtime_exited()` cleared the typing set and said why in as many
  words -- and left the pending queue and the turn table, which the same
  sentence is true of. Deliveries ack at the socket and libreclaw's queue is
  in memory, so messages handed to a child that died are gone while their
  `TurnSetup` entries stayed to be popped by the *next* turns in those rooms:
  a fresh question inherited a lost peer exchange's `replies: FALSE` and the
  answer was dropped as a sign-off. The finished-turn table goes too --
  `clawt_agent_get_hop_depth()` falls back to it, and that gates which tools
  the agent is offered at all.
- **A turn a restart cut is rerun once, and only if nothing outward is
  known of it.** Deliveries ack at the socket, so the mailbox keeps a turn
  record per delivery until the room's falling edge (or
  `clawt_agent_close_running_turns()` when the daemon ends the turn). A
  successful outward call marks it -- `clawt_mcp_tools_outward_label()`
  from the tool's action class; peer messages are inward. When a process
  ends and at daemon start, `clawt_daemon_turns_recover()` requeues an
  unmarked, never-rerun turn's items and ends every other one with an
  `interrupted` notice, deleting the record in the same transaction. Do
  not close records in `clawt_agent_clear_typing()`: a dying process
  clears its typing set too, and those open records are the whole point.
  A stop somebody asked for (`agent.stop`, an approved rebuild) abandons
  its turns first, so its own state change has nothing left to rerun.
- **Tasks and incidents are stored; change one through the manager or
  save it.** `ClawtTaskManager` writes every transition to `tasks.db`
  (`ClawtTaskStore`) before it emits `task-changed`. A field set on a task
  directly with `clawt_task_set_*()` -- as `tool_delegate` does right after
  `create`, or a handoff's `clawt_task_transfer_owner()` -- is lost to the
  next restart unless the caller follows it with
  `clawt_task_manager_save()`, which also refiles a changed parent in the
  children index. A new `ClawtTask` field goes in `clawt_task_to_json()`
  and `clawt_task_new_from_json()` and nowhere else on disk; a new incident
  field in `incident_to_json()`/`incident_from_json()`. Restoring is
  silent (no signal, no flush) and happens before anything connects; a
  restart then fails only the tasks nothing is carrying
  (`clawt_daemon_tasks_reconcile()`). Never word a task or incident list as
  "held in memory" again unless the store is absent:
  `clawt_task_list_caption()` decides.
- **Ask the task-state predicates; never compare states.**
  `clawt_task_state_is_finished()`, `_is_active()`, `_is_cancellable()`,
  `_is_retryable()` and `clawt_task_state_nick_is_cancellable()` classify
  every `ClawtTaskState`; a switch over the enum names every value with no
  `default:`. `unassigned`, `blocked` and `review` (0.36.0) are not finished
  and not active: nothing that watches an assignee's work (turn timeouts,
  crash handling, orphaning, the idle guard, the restart reconcile) may
  touch them, and a client's Cancel is offered on them. A note on a task
  publishes `task.noted`, never `task.changed`, which settle notices and
  incidents hang off.
- **A fleet pack never carries a secret, and never widens.** Export
  strips by the schema's SECRET type *and* by credential-shaped names,
  listing each in `to_fill`; a new key holding a credential needs one of
  the two. Import refuses any item that turns on a DANGEROUS-flagged
  setting unless `allow_dangerous`, holds agents, imports skills disabled,
  and never overwrites a persona file. Mark a new dangerous key
  `CLAWT_SCHEMA_FLAG_DANGEROUS` and the import guard covers it.
- **Versions are caught at the write path, not the caller.** Config
  versions come from the observer `clawt_config_save()` calls, skill
  versions from the library's `skill-written` signal in its one write
  path; a new way to save either is kept without touching the history.
  Persona files have no single writer (agents edit their own), so they
  are recorded at `agent.file_write` and on every render. A restore goes
  back through the edit path (config parsed, written, reloaded; skills
  through `clawt_skill_library_replace()`), never a raw file write.
- **A project is placed once, through `clawt_daemon_project_place()`.**
  It resolves the project, stores its brief on the task (the contract
  text must not change after the task is made), applies the project's
  reviewer and asks `clawt_daemon_project_admit()`. Any new door that
  makes or releases work in a project goes through admit too -- a hard
  stop that one door skips is no stop. Spend comes from the usage ledgers
  over `clawt_task_store_project_tasks()`, never from a second counter.
  The PROJECTS.org region never carries live spend: an identity file
  that changes every turn is a prompt that never settles.
- **A checkout paragraph is part of the assignment contract.** Compose an
  assignment's closing text with `clawt_task_assignment_guidance_for()`
  whenever the task is in hand, never the bare
  `clawt_task_assignment_guidance()`: the daemon recognises an assignment
  by that exact suffix (trying the full one, then the bare), and the
  checkout fields it reads are stored on the task, so the text matches
  across a hold and a restart. Git for checkouts goes through
  `clawt-task-checkout.c` (non-interactive, one `safe.directory`), and
  removal through `clawt_daemon_tasks_remove_checkout_start()` (git on a
  worker, VENTURE #411), which refuses
  active and dirty checkouts and keeps the branch. A trigger's checkout
  paragraph goes above its payload fence, never after it.
- **Ask a reviewer on `review-requested`, never on the `review` state.**
  A task sits in `review` through comments and other changes, and each
  one emits `task-changed`; the manager emits `review-requested` once per
  result (finished, or escalated to the operator). Every verdict goes
  through `clawt_daemon_tasks_review()`, whichever door it came from (the
  tool, `task.review`, the inbox's `review-<task>` decision), so the other
  doors close and the assignee is told the same way. A reviewer is
  resolved once, at creation, by `clawt_task_resolve_reviewer()`, and is
  never the assignee.
- **A stored question with an in-memory asker outlives the asker.** A policy
  ask is a decision on disk and a waiting call in the daemon's memory, so
  an interrupted turn, a stopped agent or a restarted daemon left the
  decision open with an Approve that could do nothing.
  `clawt_daemon_policy_abandon()` withdraws an agent's asks wherever its
  turn settles, and policy setup dismisses every open ask, since a fresh
  daemon waits on none. Found by pressing Stop in a live check, not by a
  test.
- **A restart nobody asked for still has to move the state.** The restart
  policy respawns from inside `ClawtAgentRuntime`, not through
  `clawt_agent_start()`, and nothing connected to `::started` -- so a
  recovered agent stayed ERROR for ever while working, and `agent start` on it
  was refused with "already running", which set ERROR again. Grep for who
  connects to a signal before assuming the state machine is closed.
- **Naming a room is not permission to read it.** `room_for()` resolved any id
  straight through `clawt_room_manager_get()`, and direct rooms are
  `dm:<sorted>:<pair>` with the pairs in `clawtilla_list_agents` -- so one
  agent could read the operator's private conversation with another, or post
  into it. `rooms_visible_to()` had answered the same question correctly for
  recall the whole time, calling itself "the permission, and the whole of it".
  Put the check in the resolver both tools share.
- **A task stamps itself in seconds**; every other timestamp in the tree --
  events, alerts, messages -- is microseconds, which is what
  `clawt_time_ago_label()` takes. Handing it `clawt_task_get_created_at()` raw
  renders `20694d ago` (the epoch) on every row, and a test asserting only on
  the *shape* of a listing passes throughout. Assert on the value.
- **An agent runs a turn per room, so its turn state is per room.** `LcSession`'s
  `processing` is per session and a session is keyed on room, so one agent
  talking to three peers has three turns that can each be running. As scalars
  on the agent they shared one description and each was judged by whichever
  room wrote last -- and the reply flag is wrong both ways: a real answer
  swallowed because *another* room's turn was closed (silent), or a sign-off
  delivered because another's was not. Deliveries are tagged with their room
  and a turn takes the oldest entry for its own; arrival order and turn-start
  order are independent, so a queue drained in arrival order hands one room's
  turn another's message. The room round-trips -- router → `clawt_link_deliver()`
  → libreclaw echoes it on both the typing frame and the reply -- which is what
  makes this possible at all. A tool call still carries no room (both entry
  points are agent-scoped and `.mcp.json` is per workspace), so the agent-wide
  getters fold across the running turns and each picks the *safe* direction:
  deepest depth, a task id only when they agree, any peer origin. The fold is
  the *fallback*, not the answer: libreclaw sets `CLAWTILLA_ROOM_ID` on the
  session's CLI client, ai-glib applies a client's environment at spawn and
  the CLI spawns per turn, so `clawtilla-mcp-server` inherits it and puts it
  in the `tool.rpc` frame. A peer delivery's preamble also names the room and
  asks for it back as `turn_room` -- believed only while the agent has a turn
  running there, because a turn's description outlives its turn and a
  *finished* room would otherwise answer, buying a lower hop depth. And a turn's
  description outlives its turn, because the indicator drops before the answer
  is posted.
- **A typing indicator is a level, not an edge, and it is per room while the
  turn state is per agent.** libreclaw holds it up for a whole turn and
  re-sends it every 25 seconds (`TYPING_REFRESH_MS`), and an agent in three
  rooms raises three streams of it. Acting on the frame restarted the turn
  every 25 seconds: depth back to 0 so `max_hops` could not climb, the
  closed-exchange flag back to TRUE so sign-offs were delivered and answered,
  the origin cleared so `clawtilla_message_user`'s guard was *off*, the task
  dropped so a late delegation was parentless -- and
  `clawt_turn_watch_begin()` installs a fresh deadline, so the watchdog and
  the room timeout could not be reached by any turn worth watching. 11,869
  frames against 549 turns on a live fleet. `clawt_agent_note_typing()` keeps
  the set of rooms and reports the edge; a set, not a counter, because the
  frames neither are unique nor pair reliably. Whatever else settles a turn
  must clear the set, or the next frame is not a rising edge and the new turn
  runs with the abandoned one's state.
- **A delegated task's parent comes from the delegating agent's turn.**
  `clawtilla_delegate` passed NULL for its whole life, so every agent-created
  task was a root: `clawt_task_manager_create()`'s depth limit compared 0
  against the ceiling however long the chain was, and
  `clawtilla_task_cancel` -- whose description promises "and everything it
  spawned" -- matched on `parent_id` and found none. Two features, both
  correct, both reaching nobody, and the docs recorded the second as intended
  behaviour. `clawt_agent_get_turn_task_id()` is the wire, per delivery beside
  the hop depth. Validate the id against the manager before using it: the turn
  state is only as fresh as the last `clawt_agent_begin_turn()`, which needs a
  typing indicator, which needs a room.
- **A turn ending is not the work finishing.** An AI CLI cannot end a turn
  without writing something, so the last thing an assignee wrote is taken as
  its task's result. That is right for work-answer-done and wrong for every
  assignee that batches -- finish your share, hand the rest on, report once --
  which is what the rest of the guidance asks for. The lifecycle rewarded
  chatter. Three vetoes, all in `clawt_task_manager_complete_on_turn_end()`
  rather than at the call site: still busy, `clawtilla_task_progress` called
  this turn, or children of its own still running. A task that does end this
  way is marked inferred and says so when read, because "they said it was
  done" and "they stopped talking" need different follow-ups.
- **A broken run is reported to its lead, once, and invites nothing.**
  `ClawtIncidentDesk` listens to `task-changed` itself (a reporter
  somebody else must call is a reporter nothing calls) and files one
  incident per run -- a routine's keyed on the routine, or an hourly
  failure is a room of copies. The report is the system's voice, so the
  run's own words are escaped *and* fenced with a fence longer than any
  backtick run in them; it goes out with `invites_reply` false and no
  task id, because the lead's sign-off is neither a result nor an
  answer; and it is held while the lead is mid-turn, since the
  incidents room is a session of its own and would start a second turn
  beside the first. A person stopping an agent is not an incident:
  `clawt_incident_desk_quiet_begin()` around the orphaning.
- **`running` means the assignee started a turn on it**, set at
  `clawt_agent_begin_turn()`. Creating a task says work was handed out and
  delivering it says a mailbox took it; neither says anybody looked, because a
  stopped agent has a full mailbox and does nothing.
- A thread carries more than the answer: progress notes, guardian refusals,
  restart notices. Act only on a message arriving after the typing indicator
  drops. A task that ends late is a delay; one that ends early is a lie.
- **A filter's description is a claim about scope, and a wrong one is answered
  confidently.** `clawtilla_task_list`'s `agent_id` filtered the caller's own
  tasks by counterparty while documenting itself as "tasks involving this
  agent", so asking about a worker two levels down returned "No tasks
  involving kudu" with kudu's task running -- and then blamed a daemon restart,
  which is a plausible wrong cause and sends the reader to a different layer.
  Say what a listing looked at *and* what it did not.
- Team permissions are two gates: the *tool* is offered only to an agent that
  can assign to somebody, and the *target* is checked at call time. A refusal
  about assigning must say that talking is still allowed, or an agent reads it
  as being cut off from its peers.
- Fleet-level mistakes (two leads on one team, an undeclared team, a mount id
  in the wrong list) are **warnings**, not errors. A fleet is edited by hand
  and half-built states are ordinary. But a selector that matches nothing must
  still say so when the entry then reaches nobody.
- A fleet re-render's refusals reach the reply that asked for it. From the
  loop that is `clawt_daemon_render_fleet_queue()`: it plans the fleet a slice
  at a time off the loop's back (VENTURE #370) and its refusals arrive late,
  through the reply gate, into the `refused` array the handler wrote empty --
  so every such handler still writes one. Only the daemon's start calls
  `clawt_daemon_render_all_agents_into()`, with an array it reports itself.
  `agent.set` once wrote to clawtilla.yaml and left the agent on its old
  config.yaml, reporting success.
- An identity change needs the session **cleared**, not a restart: an AI CLI is
  not handed a system prompt when it resumes. A tool list is read at session
  start, so `tools.*` needs only a restart. `agent.set` reports
  `restart_required` and the clients give different advice for each.
- **Every region clawtilla owns in a persona is refreshed on agent start**, by
  `refresh_agent_regions()` -- one function, because the list of them at each
  call site had already drifted: a start refreshed the integrations and
  computer regions and left the tools, the skills and the operator profile to
  `clawt_daemon_render_all_agents_into()`, which a *daemon* start runs and an
  agent one does not. The tools marker said "rewritten on every start"
  throughout, so `agent restart` looked like the way to hand an agent a
  corrected file and was not. Each region compares before it writes, so
  repeating it on both paths costs a read.
- An agent believes its own `TOOLS.org` over `tools/list`, so the daemon writes
  a managed region from `clawt_mcp_tools_describe_for_agent()`, through the
  same permission gate. **That region must be the only list of tools in the
  file.** The scaffold also tabulated them, and the region was added above
  those tables rather than instead of them -- with no marker in the template
  it appended at the *end*, so the stale copy was read first. Both drifted
  again within the year. Anything the scaffold says about tools is now advice
  on when to reach for one, never an enumeration, and
  `tests/test-workspace.c` fails on a `| ~clawtilla_*~` table row appearing in
  a scaffolded file. A workspace made before that keeps its tables, so the
  generated section opens by saying it is the authoritative one -- the only
  fix that reaches a fleet already on disk.
- An agent's persona grows until it cannot start: `MAX_ARG_STRLEN` is 131072
  bytes for a **single** argv word, whatever `ARG_MAX` says.
  `clawt_workspace_measure_identity()` warns before anything fails, and the
  arithmetic is checked against `lc_agent_context_load_identity()` rather than
  reimplemented.
- **Telling the operator about something is recording it, not sending it.**
  A cross-talk summary (`orchestration.crosstalk_summary`,
  `src/core/daemon-crosstalk.c`) goes through
  `clawt_mailbox_router_record()` into the operator's room (or, with
  `crosstalk_summary_to: source`, the group or Matrix room the request came
  from -- a Matrix post is the one that leaves clawtilla), so no mailbox,
  turn, hop, guard, budget, incident or acknowledgement check ever sees it,
  and it lands in a room that is not cross-talk, so it is never summarised.
  An exchange ends on the record's own signals -- no turn running in the
  room, nothing waiting in a mailbox for it, no carried task unfinished --
  plus a quiet counted from the last *turn edge*, not the last message:
  libreclaw drops the typing indicator before it posts the answer. Read a
  message's fields from the room, not from its event: event details pass
  through `clawt_redact_secrets()`, which once turned every task id into
  `ta[REDACTED]`.

- **Between agents it is a request and one answer, not a chat** (0.34.0).
  Three things hold that, and a change to messaging has to keep all three:
  the answer is handed to the asker in the room it asked from
  (`hand_answer_back()`, `orchestration.answer_in_request_room`) as a
  system notice carrying the request context and the answer's depth, with
  the answer itself only *recorded* in the pair's room; the first message an
  agent sends the asker from the turn their request started is the answer
  (`deliver_for_tools()` marks it non-inviting and spends the turn's
  invite, so the closing text is dropped); and
  `orchestration.pair_message_budget` counts rounds of requests per pair in
  the router (`clawt_loop_guard_check_pair()` / `_count_pair()`), renewed
  only by a non-agent, non-system, non-`grok:` sender or by quiet. Do not
  send a new daemon notice at depth 0 and assume `max_hops` bounds what it
  starts: it does not, which is exactly the loop the pair budget exists
  for. A daemon notice has two texts since 0.34.2: the room records the
  message *body* and a mailbox item takes
  `clawt_message_set_delivered_body()` when set -- put what a person reads
  in the first and agent instructions in the second. Every new message
  member is written in four places (transcript, reload, `room.history`,
  the live `message` event) or it is missing from one of them. An answer
  held for any verdict must still go through `clawt_daemon_route_answer()`.
  Matrix-to-Matrix loops are libreclaw's to stop (`bot_users`,
  rendered by `fleet_matrix_users()`).

### Config

- The schema table's **order is the generated file's order**. A new top-level
  section inserted mid-way emits the remaining keys under it and then reopens
  the old one -- a duplicate top-level key YAML resolves by discarding the
  first.
- **Grep the schema for the concept, not the spelling, before adding a
  key.** 0.8.0 nearly shipped `orchestration.daily_budget_usd`, an alert
  in dollars, beside `orchestration.daily_fleet_budget_micros`, the cap
  in micro-dollars the router already enforces and already announced:
  two budgets for one day's spend, which disagree the moment either is
  set. `budget` grepped would have found it; `daily_budget_usd` did not.
- **A key whose value names an agent carries `CLAWT_SCHEMA_FLAG_AGENT_REF`.**
  `agent rename` walks the schema for that flag and rewrites every value
  so marked; a key that names an agent without it keeps the old id after
  a rename, silently. `tests/test-config-schema.c` checks only that the
  flag is on strings and lists -- it cannot see a key that should have it.
- An agent-relative key is not the schema key: `orchestration.mailbox.*` is
  `mailbox.*` inside an agent, `memories.enabled` keeps its whole name.
  `clawt_config_schema_agent_keys()` / `_agent_name()` state that once; three
  private copies made nine settings unreachable from every client.
- Every getter must fall back through the same resolver. Three did not, and
  gave three different wrong answers: a string that worked, an enum that
  returned 0 (`reject` instead of `block-sender`), and a list that never
  consulted the fleet value.
- A setter must **dispatch on `entry->type`**. Writing a list as a scalar is
  accepted, echoed, saved and read back as the default --
  `computer.host.deny_paths` denied nothing.
- A schema default is not a default unless every getter reads it. List defaults
  are comma-separated in the table; one spelling, both readers. This was fixed
  once on the agent getter, which then said above itself that it "was the only
  getter that did not" -- and the fleet one still was, so
  `orchestration.repeat_thresholds` never reached
  `clawt_daemon_turn_configure()` and repeat detection was off on every fleet
  that had not written the key by hand. Fix the rule, not the getter somebody
  noticed.
- An enum value the type does not have must not become **0**. Zero is a real,
  documented member of each of them -- `never`, `ro`, `none` -- so a typo
  selected a different working behaviour that no message could describe.
  Report it at load and fall back to the documented default.
- A relation the schema documents but does not hold is worse than one it never
  claimed. `agents.runtime.autostart` said "Defaults to defaults.autostart",
  had no row in `agent_keys[]`, and the only working copy of the rule was in
  `clawt_agent_manager_start_all()` -- which nothing calls.
  `tests/test-config-schema.c` now reads "Defaults to X" out of every doc
  string and requires the relation to exist.
- A mount is written by `add_mount_to_node()` and read by
  `mounts_from_node()`; whatever one understands, the other has to say.
  `create` and `required` were read, arrived over IPC, and were never
  written.
- Two things called "memory": `agents.memory` is libreclaw's MEMORY.md budget,
  `memories.*` is the searchable per-agent store.
- `make docs-check` scans `=key=` markup only. Agent-relative keys are written
  `~computer.vm.image~` throughout the docs, so **every `computer.*` name is
  unchecked**. Widening the scan to tildes produced 18 false positives (frame
  kinds, filenames, tool names), so the gap is recorded rather than
  half-closed.
- It **does** check that every `clawtilla_*` named in `docs/` or `README.org`
  is registered in `clawt-mcp-tools.c`. Four documented tools had never existed.
- It also fails on double-encoded UTF-8, which compiles perfectly and surfaces
  as mojibake a long way from the edit: `\xc2[\x80-\x9f]` is a C1 control and
  `\xc3[\x82\x83]\xc2` is what a two-byte character becomes. Non-ASCII in C
  sources is fine; it is the round trip through a wrong encoding that breaks.
- Adding an agent to the config does not create it. `clawt_config_add_agent()`
  plus `_save()` leaves the manager with no such agent -- `clawt_daemon_reload()`
  and `clawt_agent_manager_load()` are both required.
- A file a person edits gets a **marked region**, not a rewrite. `TOOLS.org`
  has one; `.mcp.json` reserves the `clawtilla-` prefix wholesale, so a revoked
  integration's entry disappears instead of pointing at a server nobody serves.
- Connection profiles and appearance live in the *client's* config
  (`$XDG_CONFIG_HOME/clawtilla/connections.yaml`, 0600), not `clawtilla.yaml` --
  a laptop reaching a workstation may have no fleet at all, and the client
  switches daemons at runtime.
- Resolve a binary the way `clawt-pod-bridge.c` does: beside the running
  binary, then the install location, then PATH -- and name all three when it is
  missing. A key somebody set once and forgot is a config that answers for a
  machine rather than for the software.
- A command-line variable reaches every sub-make. The `deps` target pins
  `DEBUG=0 ASAN=0 UBSAN=0`; pinning one of three knobs left libreclaw's release
  tree built with ASan and unable to build anything afterwards.

### Routines and integrations

- **Cron's oldest oddity is an OR, and only sometimes.** When *both* day fields
  are restricted the match is day-of-month OR day-of-week, so `0 0 13 * 5` is
  the thirteenth *and* every Friday. With one at `*` the other decides. Search
  four years ahead, not one -- `0 0 29 2 *` is legitimate.
- A missed run is not a failed run. `catch_up` runs once however many were
  missed, and a routine that has never run has not missed anything. Run state
  lives beside the config, never in it.
- An integration is configured inline in an agent or as a named instance with a
  scope; everything downstream goes through
  `clawt_integration_resolve_for_agent()` and a `ClawtIntegrationBinding`. Two
  code paths would be two behaviours.
- `one_per_agent` is not a nicety: libreclaw renders one `channels.<type>`
  block per agent, so a second instance has nowhere to go and would look
  configured while receiving nothing. Each type declares `identity_keys` --
  the keys that must differ between agents sharing an instance -- because a
  shared Matrix account means two agents answering as the same person, which
  reads as the fleet misbehaving. An unrecognised `scope` reaches **nobody**,
  not everybody.
- A notifier is correct precisely when nothing happens, which is why
  `integration.notify_test` ignores both the event list and the quiet hours.
  Quiet hours wrap midnight, because people sleep across it.

### Secrets

- A password may cross IPC; a token may not come back. `integration.matrix_login`
  writes the token to a 0600 file and puts the **path** in the reply. There is
  deliberately no `--password` flag -- an argument is in the shell history and
  the process table.
- A device token crosses IPC exactly once: in the `device.redeem` reply,
  to the device that redeemed the code. The daemon keeps only its SHA-256
  (`<state_dir>/devices.yaml`), `ClawtDevice` has no field to carry one,
  and the owner token is checked first and by itself, so nothing done to
  devices -- revoke, idle expiry, a damaged `devices.yaml` -- changes what
  it opens. Revoking closes live connections too: a client that stays
  connected never says hello again.
- An argv is world-readable; an environment is not. `ClawtConnectorPlan` is
  tested with a *negative* assertion: the credential must be in `envp` or a
  header and nowhere in `argv`.
- A format string from a config file must never reach `printf`. Validate it
  **and** expand it by hand.
- `expires_in` is a duration and must be stored as an absolute `expires_at`,
  computed when the response arrives. Providers disagree about whether these
  are numbers or strings.
- A device flow's normal case is an **HTTP 400** with `authorization_pending`.
  `slow_down` lengthens the interval permanently.
- Granted scopes must not be written back over requested scopes, or the
  permission erodes on every renewal. Deleting our copy of a token is not
  revocation -- call the endpoint where one exists, say so plainly where none
  does, and drop the local copy either way.
- The same NULL meant "deny everything" (a grant being enforced) and "allow
  everything" (a connector with no `tools:`). `clawt_mcp_relay_run_unfiltered()`
  says which is meant in its name. A relay that does not close the child's
  stdin never exits.
- A refusal names the feature that imposed it, supplied by the caller. The
  relay's own message told a connector-refused agent to enable a setting about
  seeing the screen.
- **The relay decides each message in one place.** `ClawtMcpRelayPolicy`
  and `clawt_mcp_relay_policy_outbound()` / `_inbound()` serve the stdio
  relay and the HTTP bridge both; the bridge once applied the tool list
  and skipped the action-rule gate entirely. The tool directory rewrites
  `<name>_call_tool` to the inner `tools/call` *before* the permitted list
  and the gate look at it, and is built from the list *after* the filter --
  so the wall and the door answer from one list, and an approval names the
  tool that runs.
- **The relay reads a server through a bounded reader, not a line at a
  time.**  ~ClawtMcpReader~ holds at most `CLAWT_MCP_RESULT_HOLD_MAX` of
  one message and writes the rest to the held result as it arrives; the
  stdio relay and the HTTP bridge both use it, and a result budget or an
  app is one more member of `ClawtMcpRelayPolicy`, never a step one
  transport takes.  A cut goes through `clawt_mcp_result_safe_cut()` --
  UTF-8, `\uXXXX` and escaped surrogate pairs -- and a held result is read
  only from the calling agent's own directory.  An MCP app's view is
  drawn only by the web client, in `sandbox="allow-scripts"` with the
  daemon-built `srcdoc`; GTK and lrg link to it.
- **A URL in a server's OAuth metadata is that server's input, not ours.**
  MCP sign-in discovery (`clawt-mcp-auth.c`) refuses redirects on every leg,
  plain http except loopback-from-loopback, and a document about another
  resource or issuer -- a public server's 401 naming `http://127.0.0.1:...`
  would otherwise aim the daemon at this machine. Hand-configured endpoints
  and `client_id` always win over what a server publishes.
- **Two accounts on one service share tool names.** Each connector is its
  own relay, so the CLI keeps the servers apart, but the model, action rules
  and decision cards see `create_issue` twice. The relay prefixes each
  account's tools with its label and refuses the bare name; never route a
  colliding name to whichever registered first.

## GTK4 and libadwaita

### Widgets that do not do what they look like they do

- **`AdwActionRow` is not activatable.** libadwaita clears
  `GtkListBoxRow:activatable` unless an `activatable-widget` is set, so
  `::row-activated` never fires. Drive a list from `::row-selected`, which also
  covers arrow keys. And the activatable widget must be a **different** widget:
  `set_activatable_widget(row, row)` recurses to a segfault while looking
  fixed.
- `AdwSwitchRow` and `AdwComboRow` derive from `AdwActionRow`; `AdwEntryRow`
  and `AdwExpanderRow` do **not**, so `adw_action_row_set_subtitle()` on one is
  a runtime assertion.
- `AdwPreferencesGroup` cannot enumerate its own rows -- it wraps each one.
  Keep your own `GPtrArray`.
- `GtkListBox` keeps its own record of its rows; remove through
  `gtk_list_box_remove()`.
- A **`GtkListBox` in a popover fires `::row-selected` the moment it opens**,
  because a popover takes focus. Context menus are plain `GtkButton`s.
- **`clawt_window_request()` runs the main loop, so anything can happen
  inside it** -- another agent chosen, the window or dialog closed, the
  daemon switched. Ask through `clawt_gtk_request()` (it counts the wait,
  which is what defers a close), present and close dialogs with
  `clawt_gtk_present_dialog()` / `clawt_gtk_close_dialog()`, and take a
  `ClawtGtkPlace` before the first request: act on what it holds, and ask
  `clawt_gtk_place_holds()` before drawing the answer. Save wrote half of
  one agent's settings onto another (VENTURE #998), and `/session new`
  opened on whoever had been clicked meanwhile (#1035). `make
  gtk-selection` refuses a function that reads the selection after a wait;
  `selection-now: WHY` in a comment answers it. A daemon switch waits for
  the last wait *on that window's client* to end, so `self->client` is the
  same one after a request, and closes the dialogs open on the old daemon.
  The composer's files are part of the selection: `send_composer()` takes
  them before its first request, and what else a send reads goes there too.
- A popover parented to a leaf widget is one of that widget's children: to a
  `GtkListBox` it makes a remove-loop spin for ever; to a `GtkEntry` the window
  **never maps at all** -- no window, no log line, nothing to attach to.
  Unparent it from `::destroy` (dispose), never a `g_object_set_data_full()`
  notify, which runs after `gtk_widget_finalize()` has already complained.
  Hold such a pointer with `g_object_add_weak_pointer()`.
- **A `GtkScrolledWindow` scrolls whatever takes the keyboard focus into view,
  and a list is a focusable widget whose origin is its first row.** So anything
  that hands the focus to the *list* -- rather than to a row -- scrolls to the
  top, and both ways of doing that were in the sidebar. A popover parented to
  the list gives the focus back to its parent when it closes, so every
  right-click sent the fleet to the top as the menu shut; and a rebuild that
  destroys the focused row hands the focus to the list on the way to
  re-selecting, so an event arriving while somebody read the bottom of a long
  sidebar pulled them back. Neither logs anything and both look like a list
  that lost its place. Parent such a popover to the **scroller**, which is
  outside the area it scrolls, and translate the gesture's coordinates with
  `gtk_widget_compute_point()`; park the focus there across a rebuild and give
  it back only to a row that was on screen, because a grab scrolls its row into
  view and a refresh must not move the view.
- `GtkPopoverMenu` follows a submenu model filled **after** it was built, which
  is what lets a menu be refilled per right-click. A stateful `GSimpleAction`
  with a string parameter renders its items as radios and hands the action the
  *target*, so menus are built from ids while the labels are names.
- A `GtkDropTarget` on a row still fires when a button fills the row -- drop
  targets are BUBBLE phase and a `GtkButton` carries no drag controller. Use
  `gtk_list_box_drag_highlight_row()` for the feedback, and unhighlight on the
  **drop** as well as on leave.

### Layout and drawing

- **A wrapping `GtkLabel` still reports the unwrapped string as its natural
  width**, and a `GtkScrolledWindow` left at the default
  `GTK_POLICY_AUTOMATIC` gives its child exactly that. So a long sentence
  makes its row as wide as itself and the whole page scrolls sideways --
  nothing is ellipsised and nothing is logged, so it reads as text that was
  cut off rather than as a page wider than the screen. `GTK_POLICY_NEVER`
  horizontally is what makes the wrap actually happen. The decisions page
  had this; every other `boxed-list` page still does, and is only saved by
  its rows being short.
- **A `GtkListBox` in a `GtkScrolledWindow` fills the viewport** unless its
  alignment says otherwise, so one short row draws a card with eight hundred
  pixels of empty frame under it. `GTK_ALIGN_START`.
- **A size request is a floor, not a cap**, so a child in a box sets the box's
  width. Use an *overlay* child for something that must cost no width (the
  chat gutter's timestamps).
- `GtkPicture:can-shrink` defaults to TRUE, making its minimum width zero. And
  **GTK has no maximum size** -- a size request is a minimum and `GtkPicture`
  takes its natural size from its paintable, so decode thumbnails at thumbnail
  size (`gdk_pixbuf_new_from_file_at_scale()` then `gdk_memory_texture_new()`).
  Use `SCALE_DOWN`, not `CONTAIN`, in a viewer.
- **GTK4 lays out from the frame clock**, not the idle queue. A queued idle
  reads the adjustment before layout, so follow `notify::upper` and
  `notify::page-size` instead. A window nobody is presenting never lays out at
  all -- `mapped` stays TRUE while the frame counter is frozen, so every widget
  looks healthy. A `GtkWidgetPaintable` must exist **before** the frame that
  fills it, and the clock has to actually tick
  (`gdk_frame_clock_get_frame_counter()` in a loop, not
  `g_main_context_iteration()`).

### Styling

- One CSS provider, **reloaded**. `add_provider_for_display()` adds rather than
  replaces, and the oldest wins ties, so fonts appear stuck after one change.
  Verify by asking a realized widget for its resolved font description.
- Pango's `<tt>` is not reachable from GTK CSS -- it resolves through
  fontconfig's monospace alias. `clawt_markdown_to_pango_full()` names the
  family in a `<span>`.
- **Model output never reaches a markup parser.** `clawt_markdown_to_pango()`
  emits markup only for structure cmark found and escapes every literal. Tags
  must stay balanced -- Pango refuses unbalanced markup and a `GtkLabel` that
  cannot parse renders *nothing*, so the client validates with
  `pango_parse_markup()` and falls back to plain text.
- A palette is a list, so check what is **not** on it. libadwaita 1.9 has 51
  colour tokens; recalling them produced 37, and every omitted name keeps stock
  GNOME's value -- one widget in the wrong grey with nothing to say which.
  `required_colors[]` and a test cover the built-in palettes; a partial palette
  on disk is supported and deliberately not warned about. Find new tokens with
  `gresource extract /usr/lib64/libadwaita-1.so.0
  /org/gnome/Adwaita/styles/gtk.css` and grep its `var(--*)`.
- `--active-toggle-bg-color` has no `@define-color` behind it at all, so
  redefining named colours cannot reach it.
- libadwaita styles panes by **position in the widget tree**: a `.sidebar-pane`
  inside a `.content-pane` is painted as a nested sidebar. `.isolated` says
  that a layout decision is not hierarchy.
- The `GtkSettings:gtk-application-prefer-dark-theme` warning comes from the
  user's `settings.ini`, not from clawtilla.
- **A coloured caption at badge size loses its horizontal strokes.** At
  `.caption`, the crossbar of a `T` and the bars of an `F` cover under a whole
  pixel; grayscale antialiasing draws them at partial alpha, and in a pale
  accent colour on a dark row there is no luminance left to spend, so the
  stroke reads as *missing* rather than thin. `HOST` and `CHIEF` did. Whether
  it is visible is a question about the monitor, so it appears on one machine
  and not the next with byte-identical software -- and asking the software what
  it drew will not show it. Render at 1x and magnify with a *point* filter.
  `.clawt-badge` is bold for this reason; `.clawt-unread-badge` and the web
  client's `.badge` already were.
- Emit **no CSS rule at all** for an appearance field somebody left empty.
  "Follow the desktop" and naming the desktop's current font look identical and
  diverge for ever. Clearing a font must reach NULL, not `""` -- an empty
  family emits `font-family: ;`, which is invalid, and GTK drops the whole
  block.

## The Web Client

- **A handler in the page head cannot reach `document.body`** -- it is null
  there, and the throw takes every later handler in the same script with it.
  Listen on `document`.
- htmx swaps with `outerHTML`, so the element a listener was bound to is gone
  after the first arrival, and `scroll` does not bubble -- the delegated
  version must be `capture`. The swap also leaves nothing to restore the scroll
  offset from.
- **A catch-all route swallows everything registered after it.** `/a/:id/:view`
  matches every path under an agent and renders the chat page with a 200, so
  the export came back as `text/html`. Register it last, from its own function.
- `clawt_web_app_last_error()` returns a **borrowed** string that the next call
  frees, and rendering makes several. Copy at the point of failure.
- `clawt_web_add()` **consumes** its child's reference; `htmx_node_add_child()`
  does not. Pairing the first with `g_autoptr` frees the object while it is
  still in the tree, and it renders as nothing -- which looks like a CSS bug.
- Never build an element by appending to a string: the typed classes escape and
  `g_string_append` does not.
- Never fetch anything at page load. The page can drive the whole fleet, and it
  must work on a tailnet with no route out. The htmx script is vendored with
  its checksum in `data/web/README.org`.
- Sanitise a CSS font family with an **allowlist** (letters, digits, space,
  hyphen, underscore, stop, comma). A denylist missed the comment-opener, and a
  CSS comment swallows the rest of the sheet.
- A palette block must come **after** the dark ones: it carries `data-theme`
  too, specificity is identical, and source order decides.
- Assert on `class="composer-inner"`, not the bare class name -- the stylesheet
  is in every page, so the bare form passes against a page that drew nothing.
- A row count cannot describe a layout whose item count changes: a
  `display: none` child is not a grid item at all. Place both children
  explicitly, and use `minmax(0, 1fr)` for a row holding a scrolling box.

## Rules Both Clients Share

- **Never add a capability to one graphical client and not the others.**
  `make parity` compares five layers across gtk, web and lrg: IPC frame
  kinds, slash commands, library enumerations, vocabularies, and declared
  affordances (one marker column per client).
- It cannot see a frame kind built with `g_strconcat()` -- name them as
  literals. Its affordance layer reads a corpus with `web-style.c` **excluded**,
  because a class name in the stylesheet is not a capability. Layers 5 needs
  declaring by hand, and cannot catch a feature nobody declared.
- Comments are text too, so a grep-based check strips `/* */` before matching
  -- in **every** layer, not the one where somebody noticed. Layers 4 and 5 did
  and layer 3 did not, so a comment reading "walked out of
  `clawt_section_count()`" reported the enumeration as walked with the loop
  under it deleted, and `clawt_page_count()`'s comment explaining that it
  deliberately has *no* `_nth()` twin made the pair look present -- a real
  failure announced about an API that does not exist. And `cmd | grep -q` under
  `pipefail` fails on success (SIGPIPE, 141). Write to a file and grep the
  file. A parity check that has never been shown to fail is a parity check that
  reports OK.
- A rule both clients apply belongs in the **library**, where it is testable
  without a window or a browser: `clawt_unread_should_count()`,
  `clawt_alert_tier_for_event()`, `clawt_chat_run_is_start()`,
  `clawt_chat_day_label()`, `clawt_chat_time_label()`,
  `clawt_chat_conversation_peer()`, `clawt_transcript_is_at_bottom()`,
  `clawt_mount_sort_scope()`, `clawt_ipc_reply_refusal_text()`,
  `clawt_task_state_tone()`, `clawt_chat_should_fold()`,
  `clawt_chat_exchange()`, `clawt_open_target_resolve()`.
- **A colour decided by comparing against a spelled-out nickname is a
  colour nobody checks.** `task_tone()` compared a `ClawtTaskState` against
  `"done"` and `"complete"` -- neither is a nickname the enum produces --
  so a completed task fell through to neutral and had never been drawn
  green, while the GTK client drew every task badge the same grey. A wrong
  colour looks like a design choice, so it reports itself to nobody.
  Resolve the nick to the enum and `switch` with **no `default:`**, and
  walk the enum in the test: `-Wswitch` names an unclassified state, and
  the test fails on a tone the stylesheet does not paint.
- Two row builders for one kind of content drift; fix it by **deleting** one.
- **A switcher does not tell you it ran out of room.** `AdwViewSwitcher` at
  `POLICY_WIDE` neither ellipsises nor overflows: it is clipped, silently, so
  eleven tabs meant the pages somebody could reach depended on the monitor --
  and on the machine it was written on they all fit. Pages are grouped into
  `ClawtSection` (six), each section drawing its own row when it holds more
  than one, walked from the library by both clients. A section's tab carries
  the **sum** of its pages' badges, or a count one level down is invisible
  until somebody opens the section -- which for Decisions defeats the point of
  having one.
- A timestamp rendered on the server is wrong before it arrives -- nothing
  re-renders an unchanged message, so a page left open says "2m ago" for an
  hour. The chat stamps the clock (24-hour: a 12-hour locale does not fit the
  avatar's slot); the lists that are *about* recency keep relative times. A
  message with no timestamp gets no stamp.
- Toasts answer a question somebody is holding right now; a condition the
  window is *in* until something changes is a **banner**, and one that arrived
  on its own goes in the alerts panel. Two of 89 toast call sites were
  notifications.
- **A polled request that fails is a toast per refresh.**
  `clawt_window_request()` toasts every failure, so a handler that reports an
  ordinary condition as an error stacks one bar per tick over the controls
  underneath -- `computer.frame` answered `NOT_FOUND` while a VM booted, once
  a second, above a panel already saying "No frame yet." Fix it where the
  condition is called a failure; `clawt_toast_should_show()` is the backstop
  for the next one, at the single choke point rather than at the 87 call sites.
- A client that loses its daemon must still be able to reach another one. The
  window opens whether or not the first connect succeeds -- a failed local
  daemon must not stand between somebody and the rest.
- **Arrange first, announce second.** `::disconnected` was emitted before the
  retry was scheduled, so `is_reconnecting()` answered FALSE inside the handler
  written to draw it. No test could see it; a polling loop always samples after
  the handler returns.
- A control that cannot represent the current value will silently replace it.
  A combo box gets an unknown value inserted into its list; a menu gets an
  entry for a team nobody declared.
- Grouping and ordering belong to whoever already decides them -- the daemon
  returns the fleet grouped, and a client gathering it itself would be a second
  answer. `agents.order` is in `clawtilla.yaml` because it is about the agents;
  which teams are collapsed is client-side because it is about the person.
- A group with nothing in it still needs its heading when the heading is the
  drop target. And when a sentinel and a real value can both be absent
  (`team: ""` vs no key at all), they need different spellings.
- A drag carries the **id**, never the widget -- a refresh can arrive mid-drag.
  The drop sends the whole list, so one frame describes the arrangement
  completely.

## Things to NEVER Do

- Never hand-edit `data/example-config.yaml`, `data/default-config.yaml` or
  `docs/configuration-options.org` -- run `make config-files`
- Never write a hand-maintained list of an option's keys or values. Walk the
  schema, or the library's own `_count()`/`_nth()` enumeration
- Never state a relationship between two config keys anywhere but the schema
- Never write a config value without dispatching on what the schema says it is
- Never leave a generated file naming the same top-level key twice; YAML keeps
  the last and silently discards everything under the first
- Never add a JSON member whose name is already in that object
- Never decide there is nothing to build from state clawtilla remembers
- Never let a missing vfunc answer TRUE. A missing feature that reports
  failure is a gap; one that reports success is a lie
- Never offer a lifecycle verb for a computer type that cannot honour it --
  ask `clawt_computer_type_has_machine()`
- Never write a distribution's package names, service units or binary locations
  straight into the cloud-init seed; everything but the package manager is per
  family
- Never route what a guest's graphical session writes through the workspace
  share -- the account that writes it and the account that owns the share
  are never the same one
- Never let a libvirt domain name no emulator, no CPU and no video device --
  libvirt fills each in with something wrong
- Never write a config key whose documentation names an event the code does not
  have
- Never silently downgrade confinement; a missing `bwrap` is a SHADOW agent
  with a reason
- Never let the daemon or `libclawt` link GTK
- Never pass `environ` wholesale to a spawned agent -- use the allowlist
- Never set an agent child's environment with `g_setenv()` in a test
- Never write a secret's value into an IPC response, a log line or a
  transcript; never print a bearer token from a listing command; never return a
  secret obtained on a client's behalf to that client
- Never put a connector's credential in `.mcp.json`, an environment, an argv or
  an IPC response
- Never hand a format string that came from a config file to `printf`
- Never store a granted scope list over a requested one, or a blank refresh
  token over a good one
- Never let a plugin load failure take down the daemon
- Never make the tailnet listener mandatory, and `make test` must open no
  network socket at all
- Never decide whether a test can run by touching real infrastructure
- Never let a test fixture take `defaults.workspace_root` from the defaults
- Never regenerate an agent's `.mcp.json` wholesale, or rewrite its org files
  wholesale -- clawtilla owns the `clawtilla-` keys and the marked regions only
- Never scaffold a file the agent will not read
- Never give a pod an action that runs arbitrary code
- Never add a capability to one graphical client and not the other. The
  `make parity` exception map is for decisions, not for silencing the check
- Never build an IPC frame kind with `g_strconcat()` in a client
- Never let an affordance marker in `make parity` be one the stylesheet also
  contains
- Never build an element in the web client by appending to a string
- Never let the web client fetch anything at page load
- Never widen where `clawtilla-web` listens because an address was missing
- Never register a route in the web client after `/a/:id/:view`
- Never pass `clawt_web_app_last_error()` to anything that renders
- Never pair `g_autoptr` with a helper that takes the reference (`tests/test-client-ownership.sh` scans the web and lrg clients for it; it found seven on the web Federation page and one in lrg)
- Never emit a CSS rule for an appearance field somebody left empty
- Never assert a layout with a track count when the number of items can change
- Never re-arm an async read, or schedule a timer, without naming the context;
  capture it where the source is attached, not where the work succeeded
- Never let a client record that it is subscribed only when the subscribe
  succeeded
- Never describe N deliveries with one set of fields. libreclaw runs a turn per
  message, so a per-turn decision needs a per-message record
- Never judge a message by the agent's turn state when the caller knows which
  room it is for -- an agent can be mid-turn in several at once
- Never create a task without a parent from a path that has one. A flat tree
  makes the depth limit measure nothing and the cancel cascade reach nothing,
  and neither reports that it did
- Never take the end of a turn as the end of the work without asking the task
  whether anything it handed on is still running
- Never treat a repeated signal as an edge. A typing frame, a keepalive and a
  refresh all arrive again while nothing has changed; derive the edge from
  state you keep, and clear that state wherever the thing it describes can
  end another way
- Never lex a command line into an argv and spawn it without saying that the
  shell operators in it did nothing
- Never add a mount to a computer without going through
  `clawt_computer_add_mount()` -- it is where the backend fills in the type,
  and a VM mount left untyped gets a `<filesystem>` device with no fstab entry
- Never let a limit be a float -- a threshold has to have exactly one value
- Never write a test that can hang where it could fail
- Never toast a condition the banner is already holding open
- Never guard a shared resource with a probe when the question is ownership --
  `<state_dir>` is one daemon's at a time, and a `flock` is what says so
- Never write a `switch` over a state enum with a `default:` when the default
  is the permissive answer -- name every value so `-Wswitch` catches the next
  one
- Never write a module handler that reads only one argument marshalling
- Never sleep uninterruptibly on a thread something has to join
- Never read the config, an agent, a computer, the decisions or the routine
  runner from a condition check's worker; ask through
  `clawt_daemon_condition_on_main()`, which answers with a copy or a reference
- Never let a client decide whether a name is a team
- Never accept a value the same daemon can already prove it will refuse
  later. Refuse it where it arrives, and make sure some client can spell the
  remedy the refusal names
- Never overwrite a loadable module in place. `cp` opens with `O_TRUNC`, and
  truncating a mapped file unmaps its pages from every mapping -- COW pages
  included -- so a running process faults new text back in over an
  unrelocated GOT and dies. Copy to a temporary name and `mv` it into place
- Never let a selector that matches nothing stay silent when the entry it is on
  then reaches nobody
- Never cast a libadwaita row with `ADW_ACTION_ROW()` without knowing which
  kind it is -- `AdwSwitchRow` and `AdwComboRow` are action rows,
  `AdwEntryRow` and `AdwExpanderRow` are not, and the wrong half compiles.
  `clawt_gtk_set_row_hint()` dispatches; `make adw-row-cast` catches the rest
- Never read a member off a daemon reply without checking the
  `json_builder_set_member_name()` that produces it, and never read a JSON
  boolean with the string reader -- both fail to the fallback in silence
- Never apply a size limit to something already read. Bound what accumulates
- Never grant a path in a predicate without granting it in whatever builds
  the sandbox
- Never call `clawt_client_request()` from `clients/lrg/` -- its wait
  iterates the main context from inside a frame; use `clawt_lrg_request()`
- Never link a second yaml-glib into `clawtilla-lrg`; libregnum's is the
  one, and `make lrg-yaml-check` says whether it may be
- Never give a client's affordance row fewer markers than there are
  clients; an empty column is a declaration that covers nothing
- Never push to master without approval -- except a version bump, which is
  pushed with its tag at once (see Versioning)
