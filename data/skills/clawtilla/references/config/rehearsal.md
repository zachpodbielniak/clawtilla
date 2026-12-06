# Configuration: `rehearsal`

GENERATED FILE -- do not edit.  Produced from
`src/config/clawt-config-schema.c` by `make config-files`.

The full documentation of every key in this section.  The index of
all of them is ../config-keys.md.

## `rehearsal`

Rehearsals: a piece of work run against throwaway copies of the agents
it involves, so its consequences can be read before anything leaves
the machine. Reads run for real; every call that would reach outside
the fleet is recorded and answered with a stub. See docs/rehearsals.org.

These are the defaults a rehearsal starts with; `clawtilla rehearse`
and clawtilla_rehearse may ask for less, never for more than
max_agents.

### `rehearsal.budget_usd`

- Type: number
- Default: `2.0`
- Since: 0.83.0

The most one rehearsal may spend, in US dollars, across every copy.

Its spend is charged to the usage ledger as rehearsal:<id>, never to a
real task's budget. A watchdog ends the rehearsal when it is reached,
with the report so far. A rehearsal started with a budget of its own
uses that instead.

### `rehearsal.max_turns`

- Type: integer
- Default: `40`
- Since: 0.83.0

The most turns one rehearsal may run, counted across every copy. The
watchdog ends it at the next turn past this.

### `rehearsal.max_agents`

- Type: integer
- Default: `4`
- Since: 0.83.0

The most agents one rehearsal copies, the first included. A
delegation to one more is not made: it is recorded as contained, and
the live agent is not reached either.

### `rehearsal.keep_days`

- Type: integer
- Default: `14`
- Since: 0.83.0

Days a finished rehearsal's report and transcripts are kept under
<state_dir>/rehearsals. The copies themselves are removed as soon as
it finishes. Pruned at start and then hourly; 0 keeps them all.
