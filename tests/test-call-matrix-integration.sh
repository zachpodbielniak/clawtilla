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
#   5. somebody the agent does not answer, whose device is verified all the
#      same, joins the call and talks: nothing of it is written down;
#   6. everybody hangs up: the agent leaves, and the call's session is put away;
#   7. the agent calls its operator (clawtilla_call_user, as its CLI does):
#      the other client rings, answers, and hears what the agent has to say;
#      the agent is told that it was answered (VENTURE #1072).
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
# CLAWT_CALL_LIVE_SABOTAGE=no-stranger makes the third account one the agent
# answers, and must fail in step 5.
# CLAWT_CALL_LIVE_SABOTAGE=no-permission does not let the agent call, and
# must fail in step 7.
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
# Another build of it calls from another matrix-glib: lattice's, say.
PEER_BIN="${CLAWT_CALL_PEER:-${BUILD}/integration/clawt-matrix-peer}"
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
	"${BUILD}/clawtilla-mcp-server" \
	"${PEER_BIN}" "${SPEECH_BIN}" "${LIBRECLAW}"
do
	[[ -x "${binary}" ]] || skip "no ${binary}: make all, with MATRIX_GLIB=1"
done
grep -aq 'matrix-forget' "${LIBRECLAW}" ||
	skip "${LIBRECLAW} was built without MATRIX_GLIB=1"
case "${SABOTAGE}" in
	''|no-verify|no-stranger|no-permission) ;;
	*) echo "${NAME}: CLAWT_CALL_LIVE_SABOTAGE must be no-verify, no-stranger or no-permission"; exit 2 ;;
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
OTHER_IN_FD=''
MCP_IN_FD=''

cleanup () {
	local rc=$?
	local pid

	# A second TERM must not cut this short: containers would outlive it.
	trap '' INT TERM HUP
	[[ -n "${VERIFY_IN_FD}" ]] && exec {VERIFY_IN_FD}>&- 2>/dev/null
	[[ -n "${MCP_IN_FD}" ]] && exec {MCP_IN_FD}>&- 2>/dev/null
	[[ -n "${OTHER_IN_FD}" ]] && exec {OTHER_IN_FD}>&- 2>/dev/null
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
	for log in peer.out peer.err other.out other.err verify.out check.out status.out speech.out mcp.out mcp.err daemon.log \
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
if [[ "${STACK}" == 'synapse' ]]
then
	# tuwunel speaks both on one port; Synapse has a port for each.
	pick_port; CLIENT_PORT="${PORT}"
	HS="http://127.0.0.1:${CLIENT_PORT}"
fi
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
	AS_TOKEN="$(secret 32)"
	HS_TOKEN="$(secret 32)"
	cat > "${RUN}/servers/lk-jwt-service.yaml" <<YAML
id: lk-jwt-service
url: null
as_token: ${AS_TOKEN}
hs_token: ${HS_TOKEN}
sender_localpart: _lk_jwt_service
namespaces:
  users: [{exclusive: false, regex: ".*"}]
io.element.msc4502.scopes: ["urn:matrix:client:io.element.msc4502:rooms:is_joined"]
io.element.msc4512.proxy_prefix: rtc/livekit
io.element.msc4512.proxy_url: "http://127.0.0.1:${JWT_PORT}"
YAML
	cat > "${RUN}/servers/homeserver.yaml" <<YAML
server_name: "${SERVER_NAME}"
public_baseurl: "${HS}/"
pid_file: /data/homeserver.pid
signing_key_path: /data/signing.key
report_stats: false
macaroon_secret_key: "$(secret 24)"
form_secret: "$(secret 24)"
tls_certificate_path: /servers/cert.pem
tls_private_key_path: /servers/key.pem
listeners:
  - port: ${HS_PORT}
    bind_addresses: ["127.0.0.1"]
    type: http
    tls: true
    resources: [{names: [client, federation]}]
  - port: ${CLIENT_PORT}
    bind_addresses: ["127.0.0.1"]
    type: http
    tls: false
    resources: [{names: [client, federation]}]
database:
  name: sqlite3
  args: {database: /data/homeserver.db}
media_store_path: /data/media
trusted_key_servers: []
enable_registration: true
registration_requires_token: false
enable_registration_without_verification: true
rc_registration: {per_second: 100, burst_count: 100}
rc_login:
  address: {per_second: 100, burst_count: 100}
  account: {per_second: 100, burst_count: 100}
rc_message: {per_second: 100, burst_count: 200}
app_service_config_files: [/servers/lk-jwt-service.yaml]
max_event_delay_duration: 24h
experimental_features:
  msc4143_enabled: true
  msc4502_enabled: true
  msc4512_enabled: true
matrix_rtc:
  advertise_msc4195_stable: true
  transports:
    - type: m.livekit
      url: "wss://calls.example"
    - type: livekit
      livekit_service_url: "http://127.0.0.1:${JWT_PORT}"
YAML
	chmod 644 "${RUN}/servers/"*
	run homeserver -v "${RUN}/data:/data:z" -v "${RUN}/servers:/servers:ro,z" \
		--user 0:0 --entrypoint /bin/sh "${SYNAPSE}" -c \
		'python -m synapse.app.homeserver -c /servers/homeserver.yaml --generate-keys && exec python -m synapse.app.homeserver -c /servers/homeserver.yaml'
	wait_for "${BOOT_DEADLINE}" "the homeserver did not answer" \
		curl -sf -m 2 "${HS}/_matrix/client/versions"
	run jwt "${JWT[@]}" -e "LIVEKIT_HS_SERVER_NAME=${SERVER_NAME}" \
		-e "LIVEKIT_CS_API_URL_OVERRIDES=${SERVER_NAME}=${HS}" \
		-e LIVEKIT_AS_REGISTRATION_FILE=/servers/lk-jwt-service.yaml \
		-v "${RUN}/servers:/servers:ro,z" "${JWT_SERVICE}"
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
	local auth="\"type\":\"m.login.registration_token\",\"token\":\"${REG_TOKEN}\""

	[[ "${STACK}" == 'synapse' ]] && auth='"type":"m.login.dummy"'
	curl -sf -m 10 -X POST -d "${body},\"auth\":{${auth},\"session\":\"${session}\"}}" \
		"${HS}/_matrix/client/v3/register"
}

AGENT_MXID="@agent:${SERVER_NAME}"
PEER_MXID="@peer:${SERVER_NAME}"
OTHER_MXID="@other:${SERVER_NAME}"
AGENT_PASSWORD="$(secret 18)"
register agent "${AGENT_PASSWORD}" true >/dev/null || fail "registering ${AGENT_MXID}"
( umask 077; register peer "$(secret 18)" false | yq -p json -r '.access_token' > "${RUN}/peer.token" ) ||
	fail "registering ${PEER_MXID}"
( umask 077; register other "$(secret 18)" false | yq -p json -r '.access_token' > "${RUN}/other.token" ) ||
	fail "registering ${OTHER_MXID}"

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

UNANSWERED="${OTHER_MXID}"
[[ "${SABOTAGE}" == 'no-stranger' ]] && UNANSWERED="@nobody:${SERVER_NAME}"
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
          bot_users: ["${UNANSWERED}"]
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
is_ready () {
	ctl call check --matrix > "${RUN}/check.out" 2>&1
}
wait_for "${JOIN_DEADLINE}" "call check never said ready" \
	is_ready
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

expect "${JOIN_DEADLINE}" '^ROOM '
ROOM="${LINE#ROOM }"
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

# ── 5. Somebody it does not answer ────────────────────────────────────

# as_peer <method> <what in the room> [body]
as_peer () {
	curl -sf -m 10 -X "${1}" ${3:+-d "${3}"} \
		-H @<(printf 'Authorization: Bearer %s' "$(< "${RUN}/peer.token")") \
		"${HS}/_matrix/client/v3/rooms/$(yq -n -r "\"${ROOM}\" | @uri")/${2}"
}
# Being in a call is a state event, which takes a moderator unless the
# room says otherwise: Element says so in the rooms it makes.
levels="$(as_peer GET state/m.room.power_levels |
	yq -p json -o json -I 0 '.events."org.matrix.msc3401.call.member" = 0')" ||
	fail "reading the room's permissions"
as_peer PUT state/m.room.power_levels "${levels}" >/dev/null ||
	fail "letting everybody into calls"
as_peer POST invite "{\"user_id\":\"${OTHER_MXID}\"}" >/dev/null ||
	fail "inviting ${OTHER_MXID}"
mkfifo "${RUN}/other.in" "${RUN}/verify2.in"
exec {OTHER_IN_FD}<>"${RUN}/other.in"
"${PEER_BIN}" --homeserver "${HS}" --user "${OTHER_MXID}" \
	--token-file "${RUN}/other.token" --agent "${AGENT_MXID}" \
	--deadline "${PEER_DEADLINE}" --share-all --join "${ROOM}" \
	< "${RUN}/other.in" > "${RUN}/other.out" 2> "${RUN}/other.err" &
PIDS[other]=$!

other () {
	printf '%s\n' "$*" >&"${OTHER_IN_FD}"
	wait_for "${CALL_DEADLINE}" "no '${WANT}' from the other after '${1}'" \
		grep -q -- "${WANT}" "${RUN}/other.out"
}

wait_for "${JOIN_DEADLINE}" "the other did not join" grep -q '^JOINED' "${RUN}/other.out"
exec {VERIFY_IN_FD}>&-
exec {VERIFY_IN_FD}<>"${RUN}/verify2.in"
HOME="${RUN}/home" "${BUILD}/clawtilla" -s "${RUN}/d.sock" matrix verify \
	agent "${OTHER_MXID}" --wait < "${RUN}/verify2.in" > "${RUN}/verify.out" 2>&1 &
PIDS[verify]=$!
wait_for "${JOIN_DEADLINE}" "no numbers for the other" grep -q '^DECIMALS' "${RUN}/other.out"
wait_for "${JOIN_DEADLINE}" "no numbers for the agent" \
	grep -q "Or compare the numbers: $(sed -n 's/^DECIMALS //p' "${RUN}/other.out")" "${RUN}/verify.out"
printf 'y\n' >&"${VERIFY_IN_FD}"
WANT='^VERIFIED' other match
wait "${PIDS[verify]}" || fail "matrix verify of the other failed"
unset 'PIDS[verify]'

WANT='^INCALL' other joincall
wait_for "${CALL_DEADLINE}" "the other does not see the agent" grep -q '^THERE' "${RUN}/other.out"
# Its sound does arrive in the call: the first caller is spoken to after
# it, by the same agent, on the same connection.
before="$(grep -c '^HEARD' "${RUN}/speech.out")"
printf 'speak %s\n' "${RUN}/hello.wav" >&"${OTHER_IN_FD}"
sleep 8
[[ "$(grep -c '^HEARD' "${RUN}/speech.out")" -eq "${before}" ]] ||
	fail "somebody the agent does not answer was heard"
peer speak "${RUN}/hello.wav"
heard_more () {
	[[ "$(grep -c '^HEARD' "${RUN}/speech.out")" -gt "${before}" ]]
}
wait_for "${CALL_DEADLINE}" "the caller is not heard any more" heard_more
say 'the other was not heard, and the caller still is'
WANT='^HUNGUP' other hangup

# ── 6. Hanging up ─────────────────────────────────────────────────────

peer hangup
expect "${CALL_DEADLINE}" '^HUNGUP$'
wait_for "${CALL_DEADLINE}" "the call did not end" in_status 'Nobody is on a call'
is_put_away () {
	ctl session list agent --archived | grep -q Call
}
wait_for "${CALL_DEADLINE}" "the call was not put away" is_put_away

# ── 7. The agent calls ────────────────────────────────────────────────

yq -i ".calls.matrix_user = \"${PEER_MXID}\"" "${RUN}/clawtilla.yaml" ||
	fail "saying who the operator is"
ctl config reload >/dev/null </dev/null || fail 'config reload'
if [[ "${SABOTAGE}" != 'no-permission' ]]
then
	ctl agent set agent calls.may_call_me true >/dev/null </dev/null ||
		fail 'letting the agent call'
fi
mkfifo "${RUN}/mcp.in"
exec {MCP_IN_FD}<>"${RUN}/mcp.in"
"${BUILD}/clawtilla-mcp-server" --agent agent --socket "${RUN}/d.sock" \
	--token-file "${RUN}/state/agents/agent/token" \
	< "${RUN}/mcp.in" > "${RUN}/mcp.out" 2> "${RUN}/mcp.err" &
PIDS[mcp]=$!
said="$(grep -c '^SAID The backup' "${RUN}/speech.out" || true)"
printf '%s\n' \
	'{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"call","version":"1"}}}' \
	'{"jsonrpc":"2.0","method":"notifications/initialized"}' \
	'{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"clawtilla_call_user","arguments":{"reason":"the backup failed","say":"The backup failed last night."}}}' \
	>&"${MCP_IN_FD}"
expect "${CALL_DEADLINE}" '^RUNG$'
in_status 'the backup failed' || fail "call status does not say why it rings"
[[ "${said}" -eq 0 ]] || fail "it was said before there was a call"
say 'the agent rings'
peer joincall
peer listen
# Whoever called is there first, and either can be said first.
expect "${CALL_DEADLINE}" '^(INCALL|THERE)$'
expect "${CALL_DEADLINE}" '^(INCALL|THERE)$'
wait_for "${CALL_DEADLINE}" "what it called about was not said" \
	grep -q '^SAID The backup failed last night' "${RUN}/speech.out"
expect "${CALL_DEADLINE}" '^HEARD$'
say 'what it called about was heard'
wait_for "${CALL_DEADLINE}" "the agent was not told that they answered" \
	grep -q 'They answered over Matrix' "${RUN}/mcp.out"
before="$(grep -c '^SAID And a good' "${RUN}/speech.out")"
answered_more () {
	[[ "$(grep -c '^SAID And a good' "${RUN}/speech.out")" -gt "${before}" ]]
}
peer speak "${RUN}/hello.wav"
wait_for "${CALL_DEADLINE}" "who answered gets no answer" answered_more
# Only now: what is heard before is the end of the first sentence.
peer listen
expect "${CALL_DEADLINE}" '^HEARD$'
say 'and it answers them'
peer hangup
expect "${CALL_DEADLINE}" '^HUNGUP$'
wait_for "${CALL_DEADLINE}" "the agent's call did not end" in_status 'Nobody is on a call'
peer quit
no_helper () {
	! pgrep -P "${PIDS[daemon]}" -x clawtilla-call
}
wait_for 20 "clawtilla-call is still running" no_helper
echo "${NAME}: ok ($(( SECONDS - STARTED ))s)"
