# Configuration: `calls`

GENERATED FILE -- do not edit.  Produced from
`src/config/clawt-config-schema.c` by `make config-files`.

The full documentation of every key in this section.  The index of
all of them is ../config-keys.md.

## `calls`

Calls: talking to an agent out loud (clawtilla call AGENT).

What you say is written down by the service under calls.hear and goes
to the agent as a message; what it answers is read out by the one under
calls.speak. Neither is set to begin with, and there are no calls until
both are. No sound is ever kept, only the words.
See docs/calls.org.

### `calls.enabled`

- Type: boolean
- Default: `true`
- Since: 0.107.0

Whether agents can be called at all. Which ones can is calls.enabled on
each agent.

## `calls.hear`

What turns a caller's voice into words.

### `calls.hear.service`

- Type: enum
- Values: none, local, openai, stream, xai
- Default: `none`
- Since: 0.107.0

local: a model on the daemon's machine; no sound leaves it. Needs
sherpa-onnx and a model (clawtilla call models). openai: a server with
OpenAI's audio API, such as whisper.cpp's own, or OpenAI. stream: a
server with ai-glib's streaming protocol (a ws:// address). xai: xAI's
speech service. none: nothing, so no calls.

With any but local, a caller's voice is sent to that address. A client
says so during the call when it is another machine's.

### `calls.hear.url`

- Type: string
- Default: unset
- Since: 0.107.0

The service's address, for instance http://127.0.0.1:8080/v1. For
openai, one that ends in /v1 is asked at its audio/transcriptions, and
any other is used as it is. Not needed for local or xai.

### `calls.hear.model`

- Type: string
- Default: unset
- Since: 0.107.0

The model to ask the service for. For local, a name from `clawtilla
call models`, or the directory a model is in.

### `calls.hear.language`

- Type: string
- Default: unset
- Since: 0.107.0

The language that is spoken, as a code such as en. Empty leaves it to
the service.

### `calls.hear.key`

- Type: secret reference
- Default: unset
- Since: 0.107.0

The service's API key, if it wants one. Only the program that carries
the call is given it; an agent never is.

### `calls.hear.cost_micros_per_minute`

- Type: integer
- Default: `0`
- Since: 0.107.0

What the service charges for a minute of a call, in millionths of a
dollar. Added to the agent's spending when the call ends. 0 for one
that costs nothing: clawtilla does not know any service's prices.

## `calls.speak`

What gives an agent its voice.

### `calls.speak.service`

- Type: enum
- Values: none, local, openai, stream, xai
- Default: `none`
- Since: 0.107.0

As calls.hear.service. For openai, a server such as Kokoro-FastAPI; for
stream, an http:// address that answers with sound.

### `calls.speak.url`

- Type: string
- Default: unset
- Since: 0.107.0

The service's address, as calls.hear.url: beneath /v1, openai is asked
at audio/speech. Not needed for local or xai.

### `calls.speak.model`

- Type: string
- Default: unset
- Since: 0.107.0

As calls.hear.model.

### `calls.speak.voice`

- Type: string
- Default: unset
- Since: 0.107.0

The voice, as the service names it; a local model numbers them from 0.
An agent can have one of its own (calls.voice on the agent).

### `calls.speak.language`

- Type: string
- Default: unset
- Since: 0.107.0

The language to speak, as a code such as en, for a service that asks.

### `calls.speak.speed`

- Type: number
- Default: `1.0`
- Since: 0.107.0

How fast to speak: 1.2 is a fifth faster.

### `calls.speak.sample_rate`

- Type: integer
- Default: `0`
- Since: 0.107.0

The rate the service's sound has, in samples a second, for one that
sends bare samples at an unusual rate. 0 for the usual one. Speech
that is too deep and slow, or too high and fast, is this.

### `calls.speak.key`

- Type: secret reference
- Default: unset
- Since: 0.107.0

The service's API key, if it wants one.

### `calls.speak.cost_micros_per_1000_characters`

- Type: integer
- Default: `0`
- Since: 0.107.0

What the service charges to say a thousand characters, in millionths of
a dollar. As calls.hear.cost_micros_per_minute.

## `calls.realtime`

A voice model that talks to the caller itself, for the agents whose
calls.mode is realtime. It answers at once, and asks the agent for
anything that has to be known or done; calls.hear and calls.speak are
not used on such a call.

### `calls.realtime.service`

- Type: enum
- Values: none, openai, xai
- Default: `none`
- Since: 0.110.0

xai: xAI's Grok Voice. openai: OpenAI's Realtime API, or a server of
your own that speaks it (calls.realtime.url). none: agents answer their
calls themselves.

All sound of the call is sent there, and so are the agent's name,
description and SOUL.org, the last messages of your chat with it
(calls.context_messages) and its answers on the call. A client says
where to during the call. Your camera and screen are not sent there.

### `calls.realtime.url`

- Type: string
- Default: unset
- Since: 0.110.0

The service's ws:// or wss:// address. Empty for the usual one.

### `calls.realtime.model`

- Type: string
- Default: unset
- Since: 0.110.0

The voice model to ask for. Empty for grok-voice-latest or
gpt-realtime-2.1.

### `calls.realtime.voice`

- Type: string
- Default: unset
- Since: 0.110.0

The voice, as the service names it. An agent can have one of its own
(calls.voice on the agent). Empty for the service's usual one.

### `calls.realtime.key`

- Type: secret reference
- Default: unset
- Since: 0.110.0

The service's API key. Only the program that carries the call is given
it; an agent never is.

### `calls.realtime.cost_micros_per_minute`

- Type: integer
- Default: `0`
- Since: 0.110.0

What the service charges for a minute of a call, in millionths of a
dollar. Added to the agent's spending when the call ends, instead of
what calls.hear and calls.speak cost.

### `calls.models_dir`

- Type: path
- Default: unset
- Since: 0.107.0

Where local speech models are kept. Empty for speech-models in
daemon.state_dir.

### `calls.max_minutes`

- Type: integer
- Default: `60`
- Since: 0.107.0

The longest a call may be, in minutes; it is ended then. 0 for no
limit.

### `calls.pause_ms`

- Type: integer
- Default: `700`
- Since: 0.107.0

How long you have to be silent before what you said goes to the agent,
in thousandths of a second (200 to 5000). Longer if it cuts you off;
shorter if it is slow to answer.

### `calls.filler`

- Type: string
- Default: `Let me check.`
- Since: 0.107.0

What the agent says when it starts to look something up and has said
nothing yet. Empty for silence.

### `calls.filler_ms`

- Type: integer
- Default: `1500`
- Since: 0.107.0

How long a tool has to have run before calls.filler is said, in
thousandths of a second.

### `calls.greeting`

- Type: string
- Default: unset
- Since: 0.107.0

What the agent says when the call is connected. Empty and it waits for
you to speak.

### `calls.context_messages`

- Type: integer
- Default: `20`
- Since: 0.107.0

How many of the last messages of your chat with the agent it is reminded
of when a call begins. A call is a conversation of its own; without
these it would not know what you were just talking about.

### `calls.summary`

- Type: boolean
- Default: `true`
- Since: 0.107.0

Whether a call leaves a note in your chat. The agent writes it when you
hang up, which is one more turn, and is told it with your next message
there. Everything said is kept in the call's own session either way.

### `calls.ring_seconds`

- Type: integer
- Default: `45`
- Since: 0.110.0

How long an agent that calls you rings before it gives up and leaves a
message (10 to 120). A Matrix client stops ringing after 45 whatever
this says. Which agents may call you is calls.may_call_me on each.

### `calls.rings_per_hour`

- Type: integer
- Default: `3`
- Since: 0.110.0

How often one agent may ring you in an hour, answered or not. 0 for no
limit.

### `calls.quiet_hours`

- Type: string
- Default: unset
- Since: 0.110.0

When no agent may ring you, such as 22:00-08:00, by the daemon's clock.
An agent that tries is told, and can write instead. Empty for never;
one that cannot be read stops every ring.

### `calls.matrix_user`

- Type: string
- Default: unset
- Since: 0.110.0

Your own Matrix id, @you:example.org. An agent that calls you then rings
you there as well, in its direct chat with you, and whoever answers as
that user is taken for you. Empty and only clawtilla's clients ring.
See docs/calls-matrix.org.
