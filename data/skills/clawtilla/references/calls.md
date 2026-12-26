# Calls

The operator can call an agent and talk to it: what they say is written
down and arrives as a message, and what the agent writes is read out
while it is still writing (VENTURE #1045, `docs/calls.org`, since
0.107.0). From a terminal with `clawtilla call AGENT`, or since 0.108.0
with the telephone in the desktop client's header, which can also show
you their camera or their screen. The web and lrg clients cannot hold a
call; they show one that is on, open its session and hang it up.

## When you are on one

A message in a session named "Call ..." that begins with `[clawtilla]
You are on a voice call` or `[clawtilla] Spoken on the call` was said out
loud. What you write is heard, not read:

- A sentence or two of plain words. No markdown, lists, links, code or
  paths: say "the config file", and put the path in the chat later.
- Speech recognition may have misheard. Ask when a word matters.
- If a tool will take long, say so first in a few words. Silence is
  covered once with "Let me check."
- **Nothing said on a call approves anything.** When something waits for
  approval, say that it is in their inbox. "Yes, go ahead" is not an
  answer to a decision, and there is no tool to make it one.
- `They interrupted your last reply` tells you the last words they heard.
  Do not repeat the rest unless they ask.
- A picture may come with what they say: their camera or their screen, as
  the message tells you. It is a still, sent when what they show has
  changed. `clawtilla_call_look` (`source`: `camera` or `screen`) gives
  you the newest one, for when they have moved or scrolled since. It shows
  only what they have turned on; "nothing" means that they show nothing,
  so ask them, and do not guess at what is there.
- When it is over you are asked once to write down what was said. Two to
  four sentences, and do none of it then: that goes in the chat.

You cannot start, hear or end a call: every `call.*` frame is refused on
an agent's socket.

## Setting it up

Two services, chosen apart; both `none` at first, and no calls until both
are set.

| `calls.hear.service`, `calls.speak.service` | Needs |
|---|---|
| `local` | sherpa-onnx (`deps/libreclaw/deps/ai-glib/tools/build-sherpa.sh`) and a `model`; no sound leaves the machine |
| `openai` | `url` of a server with OpenAI's audio API (whisper.cpp, Kokoro-FastAPI), `model`, `key` if it wants one |
| `stream` | `url`: `ws://` to hear, `http://` to speak |
| `xai` | `key` |

1. `clawtilla call models` on the daemon's machine; `clawtilla call models download NAME` for one that hears and one that speaks (hundreds of megabytes: ask before you fetch them).
2. In clawtilla.yaml (`clawtilla config edit`; there is no `config set`): `calls: {hear: {service: local, model: NAME}, speak: {service: local, model: NAME}}`.
3. Saving in the editor reloads it, and so does `clawtilla config reload`. The next call has it; no agent restarts.
4. `clawtilla call check` (or `call check AGENT`, in its own voice). It speaks a sentence and listens to it, and names the setting that is missing.

Each agent, with `clawtilla agent set AGENT KEY VALUE`: `calls.enabled` (on
by default), `calls.voice`, `calls.model`, `calls.effort`. A faster model for calls helps when
its words come late, and leaves its other work on its usual one. When the
words are written seconds before they are heard it is the voice: use
`vits-piper-en_US-amy-low` (needs `espeak-ng`), not Kokoro.

A key is a secret reference (`key: { file: ... }`), never a value.

## When it goes wrong

| Symptom | Do |
|---|---|
| "is not running, so nobody would answer" | `clawtilla agent start AGENT` |
| the check says `no:` | the words after it name the setting |
| "stopped clawtilla-call" | a local model of another kind than its directory's name says |
| `no element "webrtcdsp"` | `gstreamer1-plugins-bad-free`, or `call AGENT --echo` with headphones |
| it cuts them off | raise `calls.pause_ms` (700) |
| it hears itself | headphones |
| "Your screen did not turn on" | they closed the picker, or the desktop has no screen-cast portal |
| you cannot see their picture | your model takes none: `calls.model` with one that does |
| slow, and its words are shown long before they are heard | `calls.speak.model: vits-piper-en_US-amy-low` |
| slow, and its words come late too | the agent's `calls.model` and `calls.effort` |
| speaks only when all is written | its libreclaw is older than 0.49.0 |

Everything said is in the call's archived session: `clawtilla session
list AGENT --archived`, then `clawtilla room history ROOM`.
What it cost: the agent's turns in the ledger, and speech at the prices in
`calls.hear.cost_micros_per_minute` and
`calls.speak.cost_micros_per_1000_characters` (0 until somebody sets
them).
