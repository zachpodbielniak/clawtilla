# Configuration: `checkout`

GENERATED FILE -- do not edit.  Produced from
`src/config/clawt-config-schema.c` by `make config-files`.

The full documentation of every key in this section.  The index of
all of them is ../config-keys.md.

## `checkout`

How a task's own checkout records who wrote what.

A task that names a repository gets a checkout of its own. Its commits
are made under the assignee's identity and carry Clawtilla-Task,
-Agent, -Turn and -Request trailers, both set in the checkout's own
configuration and never the repository's. See docs/tasks.org,
"Provenance in a checkout".

### `checkout.author_email`

- Type: string
- Default: `{agent}@clawtilla.invalid`
- Since: 0.82.0

The e-mail address a checkout commits as. `{agent}` is replaced by the
assignee's id; the name is always the id.

The default's .invalid domain can never be anybody's real address, and
`why` reads an author ending in what follows `{agent}` here as an
agent's even when the commit's trailers and branch are gone. Applies to
checkouts made after the change.
