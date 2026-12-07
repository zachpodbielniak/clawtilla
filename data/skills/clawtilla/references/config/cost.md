# Configuration: `cost`

GENERATED FILE -- do not edit.  Produced from
`src/config/clawt-config-schema.c` by `make config-files`.

The full documentation of every key in this section.  The index of
all of them is ../config-keys.md.

## `cost`

What kind of work the fleet's spend went on.

`clawtilla cost --by tag` groups every turn by the tags of the task it
ran for -- fix, feature, verification -- so the spend reads as kinds of
work rather than as agents or models.  A task can hold several tags,
and the report shows each overlap as its own region.

### `cost.tags`

- Type: list of strings
- Default: `feature,fix,verification,review,ops,research,chat,routine`
- Since: 0.84.0

The tags a task may carry.

  cost:
    tags: [feature, fix, verification, review, ops, research, chat,
           routine]

A fixed list, so one kind of work is one name: `clawtilla task create
--tag` and clawtilla_delegate refuse a tag not on it, and say which
are.  A name is lower-case letters, digits, '-' and '_'; `untagged`
is the report's name for turns with none, so it is not a tag.

A child task given no tags of its own takes its parent's.  The tags a
turn ran under are kept with the turn, so a pruned task's spend stays
where it was counted.

## `cost.tag_rules`

Tags for turns that ran for no tagged task, by where they came from.

  cost:
    tag_rules:
      - origin: "trigger:forge-pr-*"
        tags: [review]
      - origin: "routine:*"
        tags: [routine]
      - origin: operator
        tags: [chat]
      - origin: "channel:*"
        tags: [chat]

Matched in order against the origin `clawtilla cost --by origin`
shows, and the first match wins.  A task's own tags win over every
rule.  A turn no rule matches is counted as untagged, and the report
always shows that row, so spend nobody has classified is never out of
sight.

### `cost.tag_rules.origin`

- Type: string
- Default: unset
- Required: yes
- Since: 0.84.0

A glob on the origin, `*` and `?` as in a shell: "routine:*",
"trigger:forge-pr-*", "operator".

### `cost.tag_rules.tags`

- Type: list of strings
- Default: unset
- Required: yes
- Since: 0.84.0

The tags a matching turn is counted under, each one from cost.tags.
