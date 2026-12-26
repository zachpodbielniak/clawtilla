#!/usr/bin/env bash
# test-call-matrix-integration.sh - Call an agent over Matrix, for real
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# This file is part of clawtilla.
#
# VENTURE #1050.  The hermetic suites hold a call against a mock LiveKit
# with no media.  This one holds an encrypted call on real servers, all in
# rootless podman on 127.0.0.1, and checks what a person would notice:
#
#   1. a homeserver, LiveKit and lk-jwt-service, set up as
#      docs/calls-matrix.org says to;
#   2. `clawtilla call check --matrix` names what is missing before the
#      homeserver says where calls are held, and says ready afterwards;
#   3. a second client (clawt-matrix-peer, on the matrix-glib that lattice
#      calls with, sharing its message keys as Element does) rings the agent before it has verified it: the call
#      connects, nothing is heard, and `call status` says why;
#   4. the two verify each other, and it calls again with its camera: the
#      agent joins, hears a spoken sentence, its AI answers, the answer is
#      spoken and arrives as the sound the speech service made, with the
#      agent's face as a picture;
#   5. it hangs up: the agent leaves, and the call's session is put away.
#
# The speech service is clawt-speech-mock (a fixed sentence, a tone), and
# the AI is a fake `claude`, so nothing leaves this machine and nothing is
# paid for.
#
# CLAWT_CALL_STACK=synapse uses Synapse and the application-service
# lk-jwt-service instead of tuwunel and the standalone one.
#
# CLAWT_CALL_LIVE_SABOTAGE=no-verify leaves step 4's verification out, and
# must make the test FAIL: it is how the test was shown to hear.
#
# Behind CLAWT_TEST_INTEGRATION.  Every missing piece is a skip with a
# reason, decided without starting anything.

if [ -z "${BASH_VERSION:-}" ] || shopt -oq posix
then
	exec bash "${0}" "$@"
fi

set -euo pipefail

NAME='test-call-matrix-integration'

# What was tested with is what docs/calls-matrix.org names.  Index digests,
# so amd64 and aarch64 both work.
TUWUNEL='ghcr.io/matrix-construct/tuwunel@sha256:9f6c4e472b63fb0be4c81ad346c32cd596adc9a4370e7b455a7d4c481d869c42'
LIVEKIT='docker.io/livekit/livekit-server:v1.13.11'
JWT_ALONE='ghcr.io/element-hq/lk-jwt-service:0.10.1'
SYNAPSE='ghcr.io/element-hq/synapse:v1.167.0'
JWT_SERVICE='ghcr.io/element-hq/lk-jwt-service:0.11.0'

PULL_DEADLINE=300
BOOT_DEADLINE=60
JOIN_DEADLINE=120
CALL_DEADLINE=60
PEER_DEADLINE=900

case "${1:-}" in
	-h|--help)
		echo "Usage: CLAWT_TEST_INTEGRATION=1 CLAWT_BUILD_DIR=build/release ${NAME}.sh"
		echo ''
		echo 'Runs a homeserver, LiveKit and lk-jwt-service in rootless podman'
		echo 'and holds an encrypted call with a matrix-glib agent.'
		echo ''
		echo 'Examples:'
		echo '  make test-integration'
		echo "  CLAWT_TEST_INTEGRATION=1 bash tests/${NAME}.sh"
		echo "  CLAWT_TEST_INTEGRATION=1 CLAWT_CALL_STACK=synapse bash tests/${NAME}.sh"
		echo "  CLAWT_TEST_INTEGRATION=1 CLAWT_CALL_LIVE_SABOTAGE=no-verify bash tests/${NAME}.sh"
		exit 0
		;;
	--license)
		echo 'AGPL-3.0-or-later'
		exit 0
		;;
esac

if [[ "${CLAWT_TEST_INTEGRATION:-0}" != "1" ]]
then
	echo "${NAME}: skipped (set CLAWT_TEST_INTEGRATION=1)"
	exit 0
fi

ROOT="$(CDPATH='' cd -- "$(dirname -- "${0}")/.." && pwd)"
BUILD="${CLAWT_BUILD_DIR:-build/release}"
[[ "${BUILD}" == /* ]] || BUILD="${ROOT}/${BUILD}"
LIBRECLAW="${ROOT}/deps/libreclaw/build/release/libreclaw"
PEER_BIN="${BUILD}/integration/clawt-matrix-peer"
SPEECH_BIN="${BUILD}/integration/clawt-speech-mock"
STACK="${CLAWT_CALL_STACK:-tuwunel}"
SABOTAGE="${CLAWT_CALL_LIVE_SABOTAGE:-}"
STARTED="${SECONDS}"

skip () {
	echo "${NAME}: skipped (${1})"
	exit 0
}

# ── Can this host run it?  Nothing below starts anything. ─────────────

for tool in podman curl yq mkfifo timeout openssl espeak-ng ss
do
	command -v "${tool}" >/dev/null 2>&1 || skip "${tool} is not installed"
done
for binary in "${BUILD}/clawtillad" "${BUILD}/clawtilla" "${BUILD}/clawtilla-call" \
	"${PEER_BIN}" "${SPEECH_BIN}" "${LIBRECLAW}"
do
	[[ -x "${binary}" ]] || skip "no ${binary}: make all, with MATRIX_GLIB=1"
done
grep -aq 'matrix-forget' "${LIBRECLAW}" ||
	skip "${LIBRECLAW} was built without MATRIX_GLIB=1"
case "${SABOTAGE}" in
	''|no-verify) ;;
	*) echo "${NAME}: CLAWT_CALL_LIVE_SABOTAGE must be no-verify"; exit 2 ;;
esac
case "${STACK}" in
	tuwunel) IMAGES=( "${TUWUNEL}" "${LIVEKIT}" "${JWT_ALONE}" ) ;;
	synapse) IMAGES=( "${SYNAPSE}" "${LIVEKIT}" "${JWT_SERVICE}" ) ;;
	*) echo "${NAME}: CLAWT_CALL_STACK must be tuwunel or synapse"; exit 2 ;;
esac
timeout 30 podman info >/dev/null 2>&1 || skip "rootless podman does not answer"
for image in "${IMAGES[@]}"
do
	podman image exists "${image}" && continue
	echo "${NAME}: pulling ${image}"
	timeout "${PULL_DEADLINE}" podman pull -q "${image}" >/dev/null 2>&1 ||
		skip "cannot pull ${image} (no network?)"
done

# ── The run's own directory, containers and processes ─────────────────

# Under XDG_RUNTIME_DIR: sockaddr_un.sun_path is 108 bytes.
RUN="$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/clawt-call-XXXXXX")"
chmod 700 "${RUN}"
TAG="clawt-call-${RUN##*-}-$$"
CONTAINERS=()
declare -A PIDS=()
PEER_IN_FD=''
PEER_OUT_FD=''
VERIFY_IN_FD=''

cleanup () {
	local rc=$?
	local pid

	# A second TERM must not cut this short: containers would outlive it.
	trap '' INT TERM HUP
	[[ -n "${VERIFY_IN_FD}" ]] && exec {VERIFY_IN_FD}>&- 2>/dev/null
	[[ -n "${PEER_IN_FD}" ]] && exec {PEER_IN_FD}>&- 2>/dev/null
	[[ -n "${PEER_OUT_FD}" ]] && exec {PEER_OUT_FD}<&- 2>/dev/null
	for pid in "${PIDS[@]}"
	do
		kill "${pid}" 2>/dev/null || true
	done
	for pid in "${PIDS[@]}"
	do
		timeout 5 tail --pid="${pid}" -f /dev/null 2>/dev/null ||
			kill -KILL "${pid}" 2>/dev/null || true
		wait "${pid}" 2>/dev/null || true
	done
	if [[ "${#CONTAINERS[@]}" -gt 0 ]]
	then
		timeout 60 podman rm -f -v -t 0 "${CONTAINERS[@]}" >/dev/null 2>&1 || true
	fi
	if [[ -n "${CLAWT_CALL_KEEP:-}" ]]
	then
		echo "${NAME}: left in ${RUN}"
	else
		rm -rf "${RUN}"
	fi
	exit "${rc}"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP

fail () {
	local log
	local container

	echo "${NAME}: FAILED: ${1}"
	echo "${NAME}: after $(( SECONDS - STARTED ))s"
	for log in peer.out peer.err verify.out check.out status.out speech.out daemon.log \
		state/agents/agent/libreclaw.log
	do
		[[ -s "${RUN}/${log}" ]] || continue
		echo "---- ${log} (last 40 lines) ----"
		tail -n 40 "${RUN}/${log}"
	done
	for container in "${CONTAINERS[@]}"
	do
		echo "---- ${container} (last 15 lines) ----"
		timeout 10 podman logs --tail 15 "${container}" 2>&1 || true
	done
	exit 1
}

say () {
	echo "${NAME}: ${1} ($(( SECONDS - STARTED ))s)"
}

# A random string for passwords and tokens: the kernel's, never $RANDOM.
secret () {
	head -c "${1}" /dev/urandom | od -An -tx1 | tr -d ' \n'
}

# wait_for <seconds> <what> <command>...: until it succeeds, or fail.
wait_for () {
	local until_s=$(( SECONDS + ${1} ))
	local what="${2}"

	shift 2
	until "$@" >/dev/null 2>&1
	do
		(( SECONDS < until_s )) || fail "${what}"
		sleep 0.2
	done
}

# A port nothing has, into PORT.  Host networking, so that the address
# LiveKit gives for its media is the one that reaches it.
PORT=0
pick_port () {
	while :
	do
		PORT=$(( 20000 + $(od -An -N2 -tu2 /dev/urandom) % 12000 ))
		[[ -z "$(ss -Hltnu "sport = :${PORT}")" ]] && return
	done
}

pick_port; HS_PORT="${PORT}"
pick_port; LK_PORT="${PORT}"
pick_port; LK_TCP="${PORT}"
pick_port; LK_UDP="${PORT}"
pick_port; JWT_PORT="${PORT}"
HS="http://127.0.0.1:${HS_PORT}"
SERVER_NAME="localhost:${HS_PORT}"
REG_TOKEN="$(secret 16)"
LK_SECRET="$(secret 24)"

run () {
	local name="${TAG}-${1}"

	shift
	CONTAINERS+=( "${name}" )
	podman run -d --name "${name}" --network host \
		--label org.clawtilla.test=call-matrix "$@" >/dev/null ||
		fail "podman run ${name}"
}

# ── 1. LiveKit, the token service and the homeserver ──────────────────

mkdir "${RUN}/servers"
cat > "${RUN}/servers/livekit.yaml" <<YAML
port: ${LK_PORT}
bind_addresses: ["127.0.0.1"]
rtc:
  tcp_port: ${LK_TCP}
  udp_port: ${LK_UDP}
  use_external_ip: false
  node_ip: 127.0.0.1
  enable_loopback_candidate: true
  interfaces:
    includes: [lo]
keys:
  lk-jwt-service: ${LK_SECRET}
room:
  auto_create: false
webhook:
  api_key: lk-jwt-service
  urls: ["http://127.0.0.1:${JWT_PORT}/sfu_webhook"]
YAML

# The token service asks the homeserver who somebody is over federation,
# which is https: a certificate for this run, and it is told not to look.
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
	-keyout "${RUN}/servers/key.pem" -out "${RUN}/servers/cert.pem" -days 2 \
	-subj /CN=localhost -addext 'subjectAltName=DNS:localhost' 2>/dev/null ||
	fail "making a certificate"
chmod 755 "${RUN}/servers"
chmod 644 "${RUN}/servers/"*

run livekit -v "${RUN}/servers/livekit.yaml:/livekit.yaml:ro,z" \
	"${LIVEKIT}" --config /livekit.yaml

JWT=( -e "LIVEKIT_URL=ws://127.0.0.1:${LK_PORT}"
	-e LIVEKIT_KEY=lk-jwt-service -e "LIVEKIT_SECRET=${LK_SECRET}"
	-e "LIVEKIT_JWT_BIND=127.0.0.1:${JWT_PORT}"
	-e LIVEKIT_INSECURE_SKIP_VERIFY_TLS=YES_I_KNOW_WHAT_I_AM_DOING )

# start_homeserver <says-where-calls-are>: tuwunel, without and then with
# its rtc_transports, on a database that outlives the change.
start_homeserver () {
	cat > "${RUN}/servers/tuwunel.toml" <<TOML
[global]
server_name = "${SERVER_NAME}"
database_path = "/data/db"
address = ["127.0.0.1"]
port = ${HS_PORT}
allow_registration = true
registration_token = "${REG_TOKEN}"
trusted_servers = []

[global.tls]
certs = "/servers/cert.pem"
key = "/servers/key.pem"
dual_protocol = true

[global.well_known]
client = "${HS}"
TOML
	if [[ "${1}" -eq 1 ]]
	then
		cat >> "${RUN}/servers/tuwunel.toml" <<TOML

[[global.well_known.rtc_transports]]
type = "livekit"
livekit_service_url = "http://127.0.0.1:${JWT_PORT}"
TOML
	fi
	chmod 644 "${RUN}/servers/tuwunel.toml"
	run "homeserver-${1}" -v "${RUN}/data:/data:z" \
		-v "${RUN}/servers:/servers:ro,z" \
		-e TUWUNEL_CONFIG=/servers/tuwunel.toml "${TUWUNEL}"
	wait_for "${BOOT_DEADLINE}" "the homeserver did not answer" \
		curl -sf -m 2 "${HS}/_matrix/client/versions"
}

mkdir "${RUN}/data"
if [[ "${STACK}" == 'tuwunel' ]]
then
	run jwt "${JWT[@]}" -e "LIVEKIT_FULL_ACCESS_HOMESERVERS=${SERVER_NAME}" \
		"${JWT_ALONE}"
	start_homeserver 0
else
	fail "synapse is not written yet"
fi
wait_for "${BOOT_DEADLINE}" "lk-jwt-service did not answer" \
	curl -sf -m 2 "http://127.0.0.1:${JWT_PORT}/healthz"
wait_for "${BOOT_DEADLINE}" "LiveKit did not answer" \
	curl -sf -m 2 "http://127.0.0.1:${LK_PORT}/"
say "${STACK} at ${HS}, LiveKit at ${LK_PORT}, its tokens at ${JWT_PORT}"

# register <user> <password> <inhibit_login>: prints the login reply.
register () {
	local body="{\"username\":\"${1}\",\"password\":\"${2}\",\"inhibit_login\":${3}"
	local session

	session="$(curl -s -m 10 -X POST -d "${body}}" \
		"${HS}/_matrix/client/v3/register" | yq -p json -r '.session // ""')"
	[[ -n "${session}" ]] || return 1
	curl -sf -m 10 -X POST -d "${body},\"auth\":{\"type\":\"m.login.registration_token\",\"token\":\"${REG_TOKEN}\",\"session\":\"${session}\"}}" \
		"${HS}/_matrix/client/v3/register"
}

AGENT_MXID="@agent:${SERVER_NAME}"
PEER_MXID="@peer:${SERVER_NAME}"
AGENT_PASSWORD="$(secret 18)"
register agent "${AGENT_PASSWORD}" true >/dev/null || fail "registering ${AGENT_MXID}"
( umask 077; register peer "$(secret 18)" false | yq -p json -r '.access_token' > "${RUN}/peer.token" ) ||
	fail "registering ${PEER_MXID}"

# ── 2. The daemon, the agent and its speech ───────────────────────────

"${SPEECH_BIN}" 'good morning agent' > "${RUN}/speech.out" 2>&1 &
PIDS[speech]=$!
wait_for 10 "the speech service did not start" grep -q '^PORT ' "${RUN}/speech.out"
SPEECH="http://127.0.0.1:$(sed -n 's/^PORT //p' "${RUN}/speech.out")/v1"

# The agent's AI.  On a call its process is kept and each turn is a line
# on its stdin; anywhere else a turn is a process of its own.
mkdir -p "${RUN}/bin" "${RUN}/home"
cat > "${RUN}/bin/claude" <<'FAKE'
#!/usr/bin/env bash
set -euo pipefail
kept=0
for arg in "$@"
do
	[[ "${arg}" == '--version' ]] && { echo '2.1.0 (Claude Code)'; exit 0; }
	[[ "${arg}" == '--input-format' ]] && kept=1
done
answer () {
	local text='Noted.'

	[[ "${1}" == *'good morning agent'* ]] && text='And a good morning to you.'
	printf '{"type":"stream_event","event":{"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"%s"}}}\n' "${text}"
	printf '{"type":"result","subtype":"success","is_error":false,"result":"%s","session_id":"call"}\n' "${text}"
}
if [[ "${kept}" -eq 1 ]]
then
	while IFS= read -r line
	do
		answer "${line}"
	done
else
	answer "$* $(timeout 10 cat || true)"
fi
FAKE
chmod 700 "${RUN}/bin/claude"

cat > "${RUN}/clawtilla.yaml" <<YAML
daemon:
  tailscale: false
  state_dir: ${RUN}/state
  socket: ${RUN}/d.sock
  automation_dir: ${RUN}/pods
secrets:
  dir: ${RUN}/secrets
skills:
  dir: ${RUN}/skills
defaults:
  workspace_root: ${RUN}/ws
  libreclaw_binary: ${LIBRECLAW}
calls:
  hear: {service: openai, url: "${SPEECH}"}
  speak: {service: openai, url: "${SPEECH}"}
agents:
  - id: agent
    enabled: true
    runtime:
      type: process
      autostart: false
      cli_path: ${RUN}/bin/claude
    model:
      provider: claude-code
      model: sonnet
    computer:
      type: none
    libreclaw:
      channels:
        matrix:
          accept_invites_from: ["${PEER_MXID}"]
YAML

HOME="${RUN}/home" XDG_CONFIG_HOME="${RUN}/home/.config" \
XDG_DATA_HOME="${RUN}/home/.local/share" XDG_STATE_HOME="${RUN}/home/.local/state" \
XDG_CACHE_HOME="${RUN}/home/.cache" \
	"${BUILD}/clawtillad" -c "${RUN}/clawtilla.yaml" > "${RUN}/daemon.log" 2>&1 &
PIDS[daemon]=$!
wait_for 30 "no daemon socket" test -S "${RUN}/d.sock"

ctl () {
	HOME="${RUN}/home" timeout 60 "${BUILD}/clawtilla" -s "${RUN}/d.sock" "$@"
}

ctl integration add mx matrix "homeserver=${HS}" encryption=true \
	require_mention=false scope=none >/dev/null </dev/null || fail 'integration add'
ctl integration matrix-login mx "${HS}" agent <<<"${AGENT_PASSWORD}" >/dev/null ||
	fail 'matrix-login'
ctl integration scope mx agent >/dev/null </dev/null || fail 'integration scope'

# What is missing is said, before and after the homeserver is mended.
ctl call check --matrix > "${RUN}/check.out" 2>&1 &&
	fail "call check found nothing missing"
grep -q 'it is not running' "${RUN}/check.out" ||
	fail "call check did not say that the agent is stopped"
if [[ "${STACK}" == 'tuwunel' ]]
then
	grep -q 'names no call server' "${RUN}/check.out" ||
		fail "call check did not miss the call server"
	podman stop -t 10 "${TAG}-homeserver-0" >/dev/null || fail "stopping the homeserver"
	start_homeserver 1
fi
ctl agent start agent >/dev/null </dev/null || fail 'agent start'
wait_for "${JOIN_DEADLINE}" "call check never said ready" \
	eval 'ctl call check --matrix > "${RUN}/check.out" 2>&1'
say "$(head -n 1 "${RUN}/check.out")"

# ── 3. The other client, and a call before it is verified ─────────────

mkfifo "${RUN}/peer.in" "${RUN}/peer.pipe" "${RUN}/verify.in"
exec {PEER_IN_FD}<>"${RUN}/peer.in"
exec {PEER_OUT_FD}<>"${RUN}/peer.pipe"
GST_DEBUG_NO_COLOR=1 "${PEER_BIN}" --homeserver "${HS}" --user "${PEER_MXID}" \
	--token-file "${RUN}/peer.token" --agent "${AGENT_MXID}" \
	--deadline "${PEER_DEADLINE}" --share-all \
	< "${RUN}/peer.in" > "${RUN}/peer.pipe" 2> "${RUN}/peer.err" &
PIDS[peer]=$!

# expect <deadline> <pattern>: the peer's lines until one matches (LINE).
LINE=''
expect () {
	local until_s=$(( SECONDS + ${1} ))

	while :
	do
		(( SECONDS < until_s )) || fail "no '${2}' from the peer within ${1}s"
		kill -0 "${PIDS[peer]}" 2>/dev/null || fail "the peer exited before '${2}'"
		LINE=''
		IFS= read -r -t 1 -u "${PEER_OUT_FD}" LINE || continue
		printf '%s\n' "${LINE}" >> "${RUN}/peer.out"
		[[ "${LINE}" == ERROR* ]] && fail "the peer said: ${LINE}"
		[[ "${LINE}" =~ ${2} ]] && return
	done
}

peer () {
	printf '%s\n' "$*" >&"${PEER_IN_FD}"
}

in_status () {
	ctl call status > "${RUN}/status.out" 2>&1 && grep -q -- "${1}" "${RUN}/status.out"
}

expect "${JOIN_DEADLINE}" '^JOINED$'
say 'the agent is in the encrypted chat'

espeak-ng -w "${RUN}/hello.wav" 'Good morning, agent. Can you hear me well today?' ||
	fail "making a voice"

peer call
expect "${CALL_DEADLINE}" '^INCALL$'
expect "${CALL_DEADLINE}" '^THERE$'
wait_for "${CALL_DEADLINE}" "call status does not say who is on the call" \
	in_status 'with .*over Matrix'
wait_for "${CALL_DEADLINE}" "nobody said why the call is silent" in_status 'verif'
say "unverified: $(grep -i 'verif' "${RUN}/status.out" | sed 's/^ *//')"
grep -q '^HEARD' "${RUN}/speech.out" && fail "an unverified device was heard"
peer hangup
expect "${CALL_DEADLINE}" '^HUNGUP$'
wait_for "${CALL_DEADLINE}" "the first call did not end" in_status 'Nobody is on a call'

# ── 4. Verified, and heard ────────────────────────────────────────────

if [[ "${SABOTAGE}" != 'no-verify' ]]
then
	exec {VERIFY_IN_FD}<>"${RUN}/verify.in"
	HOME="${RUN}/home" "${BUILD}/clawtilla" -s "${RUN}/d.sock" matrix verify \
		agent "${PEER_MXID}" --wait < "${RUN}/verify.in" > "${RUN}/verify.out" 2>&1 &
	PIDS[verify]=$!
	expect "${JOIN_DEADLINE}" '^DECIMALS '
	numbers="${LINE#DECIMALS }"
	wait_for "${JOIN_DEADLINE}" "the two screens do not agree" \
		grep -q "Or compare the numbers: ${numbers}" "${RUN}/verify.out"
	peer match
	printf 'y\n' >&"${VERIFY_IN_FD}"
	expect "${JOIN_DEADLINE}" '^VERIFIED$'
	wait "${PIDS[verify]}" || fail "matrix verify failed"
	unset 'PIDS[verify]'
	say 'verified both ways'
fi

peer videocall
expect "${CALL_DEADLINE}" '^INCALL$'
expect "${CALL_DEADLINE}" '^THERE$'
wait_for "${CALL_DEADLINE}" "the call is not live" in_status ' live '
expect "${CALL_DEADLINE}" '^SAW '
say "the agent shows its face, ${LINE#SAW }"
peer listen
peer speak "${RUN}/hello.wav"
wait_for "${CALL_DEADLINE}" "the agent heard nothing" grep -q '^HEARD' "${RUN}/speech.out"
say 'the agent heard'
wait_for "${CALL_DEADLINE}" "the agent did not say its answer" \
	grep -q '^SAID And a good morning to you' "${RUN}/speech.out"
expect "${CALL_DEADLINE}" '^HEARD$'
say 'its answer was heard'
in_status 'verif' && fail "a verified call still says it is not"

# ── 5. Hanging up ─────────────────────────────────────────────────────

peer hangup
expect "${CALL_DEADLINE}" '^HUNGUP$'
wait_for "${CALL_DEADLINE}" "the call did not end" in_status 'Nobody is on a call'
wait_for "${CALL_DEADLINE}" "the call was not put away" \
	eval 'ctl session list agent --archived 2>/dev/null | grep -q Call'
peer quit
wait_for 20 "clawtilla-call is still running" \
	eval '! pgrep -P "${PIDS[daemon]}" -x clawtilla-call'
echo "${NAME}: ok ($(( SECONDS - STARTED ))s)"
