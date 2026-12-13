# Configuration: `checkout`

GENERATED FILE -- do not edit.  Produced from
`src/config/clawt-config-schema.c` by `make config-files`.

The full documentation of every key in this section.  The index of
all of them is ../config-keys.md.

## `checkout`

How a task's own checkout records who wrote what.

A task that names a repository gets a checkout of its own. By default
its commits are made under the assignee's identity and carry
Clawtilla-Task, -Agent, -Turn and -Request trailers, both set in the
checkout's own configuration and never the repository's. See
docs/tasks.org, "Provenance in a checkout".

### `checkout.provenance`

- Type: boolean
- Default: `true`
- Since: 0.86.0

Whether clawtilla sets a hooks path and an identity in a checkout.

false writes no core.hooksPath, user.name or user.email for the
checkout, so git uses the host's own configuration and hooks, and
checkout.identity, trailers, author_name and author_email do nothing.
Use it where a global hook refuses an agent's identity or trailers.
`why` then answers from what the daemon records when each turn ends:
the sha of every commit the turn made in the checkout, with its task,
agent, turn and request, kept for provenance.keep_days. A commit the
record missed is found through the clawtilla/ branch that holds it,
without the turn, and once that branch is deleted it reads as no
agent's. A value other than true or false stops the config loading.
Applies to checkouts made after the change.

### `checkout.identity`

- Type: enum
- Values: agent, operator
- Default: `agent`
- Since: 0.84.0

Who a checkout commits as: agent or operator.

agent sets the checkout's user.name to checkout.author_name and its
user.email to checkout.author_email. operator sets neither, so git
takes the repository's or the operator's global identity and the
commits read as the operator's own. A value other than these two
stops the config loading. Applies to checkouts made after the change.

### `checkout.trailers`

- Type: boolean
- Default: `true`
- Since: 0.84.0

Whether a checkout's commits carry the Clawtilla-* trailers.

false leaves every message as written, an amend included; the
repository's own prepare-commit-msg still runs. `why` then finds a
commit's task through the clawtilla/ branch that holds it, and cannot
once that branch is deleted. A value other than true or false stops
the config loading. Applies to checkouts made after the change.

### `checkout.author_name`

- Type: string
- Default: `{agent}`
- Since: 0.84.0

The name a checkout commits as when checkout.identity is agent.
`{agent}` is replaced by the assignee's id.

Set it to the operator's name where a commit-msg hook refuses an agent's
name as the author; the Clawtilla-Agent trailer still names the agent.
Applies to checkouts made after the change.

### `checkout.author_email`

- Type: string
- Default: `{agent}@clawtilla.invalid`
- Since: 0.82.0

The e-mail address a checkout commits as when checkout.identity is
agent. `{agent}` is replaced by the assignee's id.

The default's .invalid domain can never be anybody's real address, and
`why` reads an author ending in what follows `{agent}` here as an
agent's even when the commit's trailers and branch are gone. Applies to
checkouts made after the change.

### `checkout.submodules_from_repository`

- Type: boolean
- Default: `true`
- Since: 0.89.0

Whether a cloned checkout's submodules are cloned from the
repository's own copies when it is made.

A clone is the checkout of an agent in a container, VM, distrobox or
bwrap box. For each top-level submodule whose git directory the
repository has under .git/modules, holding the commit the checkout
needs, the checkout's copy is a local clone of it -- hard-linked, no
network -- and its url is then set back to the one in .gitmodules, so
the agent's own fetches go to the real remote. Others, and nested
submodules, are left uninitialised for the agent, as before. false
leaves all of them to the agent. A worktree never has its submodules
populated by clawtilla: in a worktree `git submodule init` writes to
the configuration it shares with the repository. Applies to checkouts
made after the change.
