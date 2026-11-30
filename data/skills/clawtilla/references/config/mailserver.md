# Configuration: `mailserver`

GENERATED FILE -- do not edit.  Produced from
`src/config/clawt-config-schema.c` by `make config-files`.

The full documentation of every key in this section.  The index of
all of them is ../config-keys.md.

## `mailserver`

The fleet's Stalwart mail server, for `stalwart` inboxes.

Stalwart (AGPL-3.0) is a self-hosted mail and JMAP server. clawtilla
either runs one for you in rootless podman (`mode: managed`), the way
it runs the integration broker, or reaches one somebody else runs
(`mode: external`). Either way `clawtilla inbox provision` makes an
account per agent on it and keeps that account's credential, and the
agent's `stalwart` integration needs no `url` of its own.

A server on this machine has no public MX: mail from the internet
reaches it only through a public server that relays to it, and mail
it sends leaves through `mailserver.relay_host`. docs/inbox.org says
how to set up both.

### `mailserver.mode`

- Type: enum
- Values: off, managed, external
- Default: `off`
- Since: 0.79.0

Where the fleet's Stalwart comes from: off, managed or external.

off: there is none, and every `stalwart` integration names its own
`url`. managed: clawtilla pulls mailserver.image, keeps its data and
admin password under <daemon.state_dir>/mailserver/, and starts it
with the daemon. external: a server at mailserver.url, administered
with mailserver.admin.

### `mailserver.image`

- Type: string
- Default: unset
- Since: 0.79.0

managed: Stalwart's image, pinned to a tag.

Empty means docker.io/stalwartlabs/stalwart:v1.2.1, the release this
one was checked against. An image with no tag, or tagged latest, is
refused, as for broker.image: an upgrade of the thing holding every
agent's mail should be an edit somebody made.

### `mailserver.bind`

- Type: string
- Default: `127.0.0.1`
- Since: 0.79.0

managed: the address Stalwart's ports are published on.

Loopback by default: the daemon is the only thing that needs its
web and JMAP port. A public relay that forwards your domain's mail
in needs its SMTP port, which usually means the tailnet address
here -- never 0.0.0.0 on a machine with a public interface.

### `mailserver.http_port`

- Type: integer
- Default: `47480`
- Since: 0.79.0

managed: the host port of Stalwart's web admin and JMAP API.

### `mailserver.smtp_port`

- Type: integer
- Default: `47425`
- Since: 0.79.0

managed: the host port of Stalwart's inbound SMTP (its port 25).

Where a relay hands your domain's mail in. Not 25 on the host: a
rootless podman cannot publish a port below 1024 without a sysctl
change, and the relay can name any port.

### `mailserver.connection`

- Type: string
- Default: unset
- Since: 0.79.0

managed: which podman runs Stalwart, as computer.container.connection
says. Empty is this user's rootless podman.

### `mailserver.restart`

- Type: enum
- Values: never, on-failure, always
- Default: `always`
- Since: 0.79.0

managed: what to do when the Stalwart container stops without being
asked to: always, on-failure or never, as for broker.restart.

### `mailserver.url`

- Type: string
- Default: unset
- Since: 0.79.0

external: where the server answers JMAP, e.g. https://mail.example.org.

Its /.well-known/jmap is the session. Plain http is accepted only on
loopback or a tailnet address: an inbox credential sent in the clear
over a LAN is somebody else's to read.

### `mailserver.admin_user`

- Type: string
- Default: `admin`
- Since: 0.79.0

external: the administrator account provisioning signs in as.

managed: always `admin`, whose password clawtilla generated.

### `mailserver.admin`

- Type: secret reference
- Default: unset
- Since: 0.79.0

external: that account's password, as a secret reference.

Used to make an account per agent, and nothing else. Without it
`clawtilla inbox provision` is refused and each agent's `stalwart`
integration is given its own `username` and `token` by hand.

### `mailserver.domain`

- Type: string
- Default: unset
- Since: 0.79.0

The domain agents' addresses are on, e.g. agents.example.org.

managed: created on Stalwart at the first start, with DKIM keys it
makes and rotates; `clawtilla mailserver status --dns` prints the
records to publish. Required for provisioning in both modes.

### `mailserver.relay_host`

- Type: string
- Default: unset
- Since: 0.79.0

managed: the smarthost outbound mail leaves through.

Mail sent straight from a home connection is refused or junked by
most of the internet; a relay with a good reputation and your
domain's SPF and DKIM lined up is what gets it delivered. Empty
sends directly, which is right only for a server with a public
address and reverse DNS of its own.

### `mailserver.relay_port`

- Type: integer
- Default: `587`
- Since: 0.79.0

managed: the smarthost's submission port (587 with STARTTLS).

### `mailserver.relay_username`

- Type: string
- Default: unset
- Since: 0.79.0

managed: the account the smarthost knows this server by.

### `mailserver.relay_password`

- Type: secret reference
- Default: unset
- Since: 0.79.0

managed: that account's password, as a secret reference. It reaches
the container as an environment variable, which `podman inspect`
shows to this user and nobody else.
