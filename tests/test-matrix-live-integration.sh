#!/usr/bin/env bash
# test-matrix-live-integration.sh - Verify an agent's Matrix device for real
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# This file is part of clawtilla.
#
# VENTURE #730.  The verification prompt (#716) and Olm to-device
# verification (#603) were tested against in-process peers only.  This
# runs the whole thing against a real homeserver:
#
#   1. a Matrix homeserver in rootless podman, on loopback, at a port
#      podman picks, under a name unique to the run;
#   2. two throwaway accounts registered on it, with passwords made here;
#   3. a clawtilla daemon on a temporary state dir, an agent on the
#      matrix-glib channel with encryption, signed in through
#      `clawtilla integration matrix-login` (the operator's path);
#   4. a second client (build/<type>/integration/clawt-matrix-peer, built
#      on the same matrix-glib) opening an encrypted DM with the agent,
#      which joins on the invite (accept_invites_from);
#   5. `clawtilla matrix verify --wait` -- the CLI's verification prompt --
#      started from the agent's side; the peer accepts; the test compares
#      the CLI's seven emoji and three numbers with the peer's, as a person
#      comparing two screens would, and answers both sides;
#   6. both sides must end verified: the CLI exits 0 and the peer reports
#      both MACs checked -- in the room, in the room for one named
#      device, and (after a reload and restart that allow plaintext
#      verification messages) to the peer's device by to-device messages,
#      the route of #603 and of Element's "verify this session";
#   7. the peer sends an encrypted message, the agent (a fake `claude` that
#      echoes a nonce) answers, and the answer must arrive encrypted and
#      carry the nonce -- so the agent read the plaintext, and wrote back;
#   8. clawtilla_matrix_send, through the agent's own MCP server, names
#      the peer by user id with nothing in tools_targets: allowed by
#      accept_invites_from alone, it must land encrypted in the DM the
#      peer opened; a user nobody listed must be refused.
#
# The homeserver is tuwunel (the maintained successor of conduwuit and
# Conduit), pinned by its multi-arch index digest: it registers an
# account with a registration token and no email, starts in under a
# second, and keeps its whole database in one directory, here a tmpfs --
# so there is no volume to leave behind.  Synapse needs a shared-secret
# admin call to register without email and takes several seconds to
# start; Conduit is slower to see releases.
#
# CLAWT_MATRIX_LIVE_SABOTAGE=wrong-sas makes the peer show a SAS that is
# not the one it computed, and confirm it anyway; =mismatch makes it deny
# a correct one.  Either must make this test FAIL, promptly, and is how it
# was shown to catch a broken verification rather than only to pass.
# =no-invite-grant takes the peer out of the agent's accept_invites_from
# before step 7 (VENTURE #735, #738), which must FAIL the Matrix-tool
# send by user id.
#
# Behind CLAWT_TEST_INTEGRATION: it needs podman, a pull on first use,
# and the MATRIX_GLIB=1 libreclaw.  Every missing piece is a skip with a
# reason, decided without starting anything.  Nothing here reads the
# operator's own Matrix account, tokens or clawtilla state.

if [ -z "${BASH_VERSION:-}" ] || shopt -oq posix
then
	exec bash "${0}" "$@"
fi

set -euo pipefail

NAME='test-matrix-live-integration'

# tuwunel v2.1.1: the index digest, so amd64 and aarch64 (Asahi) both work.
IMAGE='ghcr.io/matrix-construct/tuwunel@sha256:9f6c4e472b63fb0be4c81ad346c32cd596adc9a4370e7b455a7d4c481d869c42'
SERVER_NAME='localhost'

# Deadlines, in seconds.  Every wait below names one.
PULL_DEADLINE=300
BOOT_DEADLINE=60
SOCKET_DEADLINE=30
JOIN_DEADLINE=120
VERIFY_DEADLINE=120
ANSWER_DEADLINE=120
PEER_DEADLINE=600

case "${1:-}" in
	-h|--help)
		echo "Usage: CLAWT_TEST_INTEGRATION=1 CLAWT_BUILD_DIR=build/release ${NAME}.sh"
		echo ''
		echo 'Runs a Matrix homeserver in rootless podman and verifies a'
		echo 'matrix-glib agent with a second client, end to end.'
		echo ''
		echo 'Examples:'
		echo '  make test-integration'
		echo "  CLAWT_TEST_INTEGRATION=1 bash tests/${NAME}.sh"
		echo "  CLAWT_TEST_INTEGRATION=1 CLAWT_MATRIX_LIVE_SABOTAGE=wrong-sas bash tests/${NAME}.sh"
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
SABOTAGE="${CLAWT_MATRIX_LIVE_SABOTAGE:-}"
STARTED="${SECONDS}"

skip () {
	echo "${NAME}: skipped (${1})"
	exit 0
}

# ── Can this host run it?  Nothing below starts anything. ─────────────

for tool in podman curl yq mkfifo timeout
do
	command -v "${tool}" >/dev/null 2>&1 || skip "${tool} is not installed"
done
[[ -x "${BUILD}/clawtillad" && -x "${BUILD}/clawtilla" ]] ||
	skip "no daemon or CLI in ${BUILD}"
[[ -x "${PEER_BIN}" ]] ||
	skip "no ${PEER_BIN}: build it with MATRIX_GLIB=1: make matrix-peer, or make DEBUG=1 matrix-peer"
[[ -x "${LIBRECLAW}" ]] || skip "no ${LIBRECLAW}"
# The same test the daemon makes: a build with the channel has matrix-forget.
grep -aq 'matrix-forget' "${LIBRECLAW}" ||
	skip "${LIBRECLAW} was built without MATRIX_GLIB=1"
case "${SABOTAGE}" in
	''|wrong-sas|mismatch|no-invite-grant) ;;
	*) echo "${NAME}: CLAWT_MATRIX_LIVE_SABOTAGE must be wrong-sas, mismatch or no-invite-grant"; exit 2 ;;
esac
# The peer's own sabotage, when it is one: no-invite-grant is the test's.
PEER_SABOTAGE=''
[[ "${SABOTAGE}" == 'no-invite-grant' ]] || PEER_SABOTAGE="${SABOTAGE}"
# Reads podman's own state; lists, starts and touches no container.
timeout 30 podman info >/dev/null 2>&1 || skip "rootless podman does not answer"
if ! podman image exists "${IMAGE}"
then
	echo "${NAME}: pulling ${IMAGE}"
	timeout "${PULL_DEADLINE}" podman pull -q "${IMAGE}" >/dev/null 2>&1 ||
		skip "cannot pull ${IMAGE} (no network?)"
fi

# ── The run's own directory, container and processes ──────────────────

# Under XDG_RUNTIME_DIR: sockaddr_un.sun_path is 108 bytes.
RUN="$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/clawt-mx730-XXXXXX")"
chmod 700 "${RUN}"
CONTAINER="clawt-mx730-${RUN##*-}-$$"
CONTAINER_MADE=0
DAEMON_PID=''
PEER_PID=''
VERIFY_PID=''
VERIFY_IN_FD=''
PEER_IN_FD=''
PEER_OUT_FD=''
MCP_PID=''
MCP_IN_FD=''

cleanup () {
	local rc=$?

	# A second TERM (timeout's, or ^C again) must not cut the cleanup
	# short: that is how a container outlives its run.
	trap '' INT TERM HUP

	# Ours only, each by the pid or the name this run gave it.
	[[ -n "${VERIFY_IN_FD}" ]] && exec {VERIFY_IN_FD}>&- 2>/dev/null
	[[ -n "${PEER_IN_FD}" ]] && exec {PEER_IN_FD}>&- 2>/dev/null
	[[ -n "${PEER_OUT_FD}" ]] && exec {PEER_OUT_FD}<&- 2>/dev/null
	[[ -n "${MCP_IN_FD}" ]] && exec {MCP_IN_FD}>&- 2>/dev/null
	for pid in "${MCP_PID}" "${VERIFY_PID}" "${PEER_PID}" "${DAEMON_PID}"
	do
		[[ -n "${pid}" ]] || continue
		kill "${pid}" 2>/dev/null || true
	done
	for pid in "${MCP_PID}" "${VERIFY_PID}" "${PEER_PID}" "${DAEMON_PID}"
	do
		[[ -n "${pid}" ]] || continue
		# A child that ignores SIGTERM gets five seconds, then SIGKILL.
		timeout 5 tail --pid="${pid}" -f /dev/null 2>/dev/null ||
			kill -KILL "${pid}" 2>/dev/null || true
		wait "${pid}" 2>/dev/null || true
	done
	if [[ "${CONTAINER_MADE}" -eq 1 ]]
	then
		# -v: the container's anonymous volumes too (it has none: tmpfs).
		timeout 60 podman rm -f -v -t 0 "${CONTAINER}" >/dev/null 2>&1 || true
	fi
	rm -rf "${RUN}"
	exit "${rc}"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP

fail () {
	echo "${NAME}: FAILED: ${1}"
	echo "${NAME}: after $(( SECONDS - STARTED ))s"
	for log in peer.out peer.err mcp.out mcp.err verify-room.out verify-device.out verify-to-device.out status.out daemon.log
	do
		[[ -s "${RUN}/${log}" ]] || continue
		echo "---- ${log} (last 40 lines) ----"
		tail -n 40 "${RUN}/${log}"
	done
	if [[ "${CONTAINER_MADE}" -eq 1 ]]
	then
		echo '---- homeserver (last 15 lines) ----'
		timeout 10 podman logs --tail 15 "${CONTAINER}" 2>&1 || true
	fi
	exit 1
}

# A random string for passwords and tokens: the kernel's, never $RANDOM.
secret () {
	if [[ $# -ne 1 ]]
	then
		echo 'secret() requires 1 positional argument'
		echo 'secret <bytes>'
		exit 1
	fi

	local bytes="${1}"

	head -c "${bytes}" /dev/urandom | od -An -tx1 | tr -d ' \n'
}

# ── 1. The homeserver ─────────────────────────────────────────────────

REG_TOKEN="$(secret 16)"
CONTAINER_MADE=1
podman run -d --name "${CONTAINER}" \
	--label 'org.clawtilla.test=matrix-live' \
	--tmpfs /data:rw,size=256m \
	-p 127.0.0.1::8008 \
	-e TUWUNEL_SERVER_NAME="${SERVER_NAME}" \
	-e TUWUNEL_DATABASE_PATH=/data/db \
	-e TUWUNEL_ADDRESS='["0.0.0.0"]' \
	-e TUWUNEL_PORT=8008 \
	-e TUWUNEL_ALLOW_REGISTRATION=true \
	-e TUWUNEL_REGISTRATION_TOKEN="${REG_TOKEN}" \
	-e TUWUNEL_ALLOW_FEDERATION=false \
	"${IMAGE}" >/dev/null || fail "podman run"

PORT="$(timeout 30 podman port "${CONTAINER}" 8008/tcp | sed -n 's/^127\.0\.0\.1:\([0-9]*\)$/\1/p' | head -n 1)"
[[ -n "${PORT}" ]] || fail "podman published no loopback port"
HS="http://127.0.0.1:${PORT}"

boot_started="${SECONDS}"
until curl -sf -m 2 "${HS}/_matrix/client/versions" >/dev/null 2>&1
do
	(( SECONDS - boot_started < BOOT_DEADLINE )) ||
		fail "the homeserver did not answer within ${BOOT_DEADLINE}s"
	sleep 0.2
done
echo "${NAME}: homeserver up at ${HS} in $(( SECONDS - boot_started ))s (${CONTAINER})"

# ── 2. Two throwaway accounts ─────────────────────────────────────────

# register <user> <password> <inhibit_login>: prints the login reply.
register () {
	if [[ $# -ne 3 ]]
	then
		echo 'register() requires 3 positional arguments'
		echo 'register <user> <password> <inhibit_login>'
		exit 1
	fi

	local user="${1}"
	local password="${2}"
	local inhibit="${3}"
	local session
	local body

	# User-interactive auth: the first call names the session, the second
	# completes the registration-token stage.
	body="{\"username\":\"${user}\",\"password\":\"${password}\",\"inhibit_login\":${inhibit}}"
	session="$(curl -s -m 10 -X POST -d "${body}" \
		"${HS}/_matrix/client/v3/register" | yq -p json -r '.session // ""')"
	[[ -n "${session}" ]] || return 1
	body="{\"username\":\"${user}\",\"password\":\"${password}\",\"inhibit_login\":${inhibit},\"auth\":{\"type\":\"m.login.registration_token\",\"token\":\"${REG_TOKEN}\",\"session\":\"${session}\"}}"
	curl -sf -m 10 -X POST -d "${body}" "${HS}/_matrix/client/v3/register"
}

AGENT_MXID="@agent:${SERVER_NAME}"
PEER_MXID="@peer:${SERVER_NAME}"
AGENT_PASSWORD="$(secret 18)"
PEER_PASSWORD="$(secret 18)"

register agent "${AGENT_PASSWORD}" true >/dev/null ||
	fail "registering ${AGENT_MXID}"
peer_reply="$(register peer "${PEER_PASSWORD}" false)" ||
	fail "registering ${PEER_MXID}"
( umask 077; yq -p json -r '.access_token' <<<"${peer_reply}" > "${RUN}/peer.token" )
[[ "$(cat "${RUN}/peer.token")" =~ ^[A-Za-z0-9._~+/=-]+$ ]] ||
	fail "the peer's registration returned no access token"
unset peer_reply

# ── 3. The daemon and the agent ───────────────────────────────────────

# The agent's AI: a fake `claude` that answers pong-<nonce> to ping-<nonce>
# and says so once in the shape Claude Code's stream-json result has.
mkdir -p "${RUN}/bin"
cat > "${RUN}/bin/claude" <<'FAKE'
#!/usr/bin/env bash
set -euo pipefail
for arg in "$@"
do
	if [[ "${arg}" == '--version' ]]
	then
		echo '2.1.0 (Claude Code)'
		exit 0
	fi
done
input="$*"
if [[ ! -t 0 ]]
then
	input+=" $(timeout 10 cat || true)"
fi
nonce="$(grep -o 'ping-[0-9a-f]*' <<<"${input}" | head -n 1 || true)"
printf '{"type":"result","subtype":"success","is_error":false,"result":"pong-%s","session_id":"mx730"}\n' \
	"${nonce#ping-}"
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

mkdir -p "${RUN}/home"
HOME="${RUN}/home" XDG_CONFIG_HOME="${RUN}/home/.config" \
XDG_DATA_HOME="${RUN}/home/.local/share" XDG_STATE_HOME="${RUN}/home/.local/state" \
XDG_CACHE_HOME="${RUN}/home/.cache" \
	"${BUILD}/clawtillad" -c "${RUN}/clawtilla.yaml" > "${RUN}/daemon.log" 2>&1 &
DAEMON_PID=$!

socket_started="${SECONDS}"
until [[ -S "${RUN}/d.sock" ]]
do
	kill -0 "${DAEMON_PID}" 2>/dev/null || fail "the daemon exited at start"
	(( SECONDS - socket_started < SOCKET_DEADLINE )) ||
		fail "no daemon socket within ${SOCKET_DEADLINE}s"
	sleep 0.1
done

# The operator's own path, verb by verb: add the integration (a new one
# says backend: matrix-glib), sign in -- the password on stdin, the token
# to a 0600 file under secrets.dir, the config pointed at it -- and only
# then hand it to the agent, so nothing renders it without a token.
ctl () {
	if [[ $# -lt 2 ]]
	then
		echo 'ctl() requires at least 2 positional arguments'
		echo 'ctl <label> <clawtilla-arg>...'
		exit 1
	fi

	local label="${1}"
	shift

	timeout 60 "${BUILD}/clawtilla" -s "${RUN}/d.sock" "$@" \
		< "${RUN}/ctl.in" > "${RUN}/ctl.out" 2>&1 ||
		fail "${label}: $(cat "${RUN}/ctl.out")"
}

: > "${RUN}/ctl.in"
ctl 'integration add' integration add mx matrix "homeserver=${HS}" \
	encryption=true require_mention=false scope=none
( umask 077; printf '%s\n' "${AGENT_PASSWORD}" > "${RUN}/ctl.in" )
ctl 'matrix-login' integration matrix-login mx "${HS}" agent
: > "${RUN}/ctl.in"
ctl 'integration scope' integration scope mx agent
ctl 'agent start' agent start agent

# ── 4. The second client and the encrypted DM ────────────────────────

mkfifo "${RUN}/peer.in" "${RUN}/peer.pipe"
# Both ends opened read-write here first, so no open blocks on the other.
exec {PEER_IN_FD}<>"${RUN}/peer.in"
exec {PEER_OUT_FD}<>"${RUN}/peer.pipe"
"${PEER_BIN}" --homeserver "${HS}" --user "${PEER_MXID}" \
	--token-file "${RUN}/peer.token" --agent "${AGENT_MXID}" \
	--deadline "${PEER_DEADLINE}" --allow-plaintext \
	${PEER_SABOTAGE:+--sabotage="${PEER_SABOTAGE}"} \
	< "${RUN}/peer.in" > "${RUN}/peer.pipe" 2> "${RUN}/peer.err" &
PEER_PID=$!

# poll_peer <pattern>: one read of up to a second from the peer.  A line
# matching the extended regex is left in LINE (status 0); anything else,
# or nothing, is status 1.  Every line is kept in peer.out.  An ERROR
# line, or the peer's exit, is a failure.
LINE=''
poll_peer () {
	if [[ $# -ne 1 ]]
	then
		echo 'poll_peer() requires 1 positional argument'
		echo 'poll_peer <extended-regex>'
		exit 1
	fi

	local pattern="${1}"
	local line
	local rc=0

	LINE=''
	IFS= read -r -t 1 -u "${PEER_OUT_FD}" line || rc=$?
	if [[ "${rc}" -ne 0 ]]
	then
		kill -0 "${PEER_PID}" 2>/dev/null ||
			fail "the peer exited before '${pattern}'"
		return 1
	fi
	printf '%s\n' "${line}" >> "${RUN}/peer.out"
	[[ "${line}" == ERROR* ]] && fail "the peer said: ${line}"
	[[ "${line}" =~ ${pattern} ]] || return 1
	LINE="${line}"
}

# expect <deadline> <pattern>: poll_peer until a line matches, or fail
# at the deadline.
expect () {
	if [[ $# -ne 2 ]]
	then
		echo 'expect() requires 2 positional arguments'
		echo 'expect <deadline-seconds> <extended-regex>'
		exit 1
	fi

	local deadline="${1}"
	local pattern="${2}"
	local until_s=$(( SECONDS + deadline ))

	until poll_peer "${pattern}"
	do
		(( SECONDS < until_s )) ||
			fail "no '${pattern}' from the peer within ${deadline}s"
	done
}

peer () {
	printf '%s\n' "$*" >&"${PEER_IN_FD}"
}

expect "${JOIN_DEADLINE}" '^SYNCED '
PEER_DEVICE="${LINE#SYNCED }"
expect "${JOIN_DEADLINE}" '^ROOM '
DM_ROOM="${LINE#ROOM }"
echo "${NAME}: encrypted DM ${DM_ROOM}"
expect "${JOIN_DEADLINE}" '^JOINED$'
echo "${NAME}: the agent joined ($(( SECONDS - STARTED ))s)"

# ── 5. The verification, through the CLI's prompt ─────────────────────

# verify_flow <label> <kind> [DEVICE]: one SAS flow started from the agent's side
# with `clawtilla matrix verify --wait`, the peer accepting.  The CLI's
# emoji and numbers are compared with the peer's, as a person compares
# two screens, both sides are answered, and both must end verified.
VERIFY_OUT=''
verify_flow () {
	if [[ $# -lt 2 || $# -gt 3 ]]
	then
		echo 'verify_flow() requires 2 or 3 positional arguments'
		echo 'verify_flow <label> <in-room|to-device> [DEVICE]'
		exit 1
	fi

	local label="${1}"
	local kind="${2}"
	local device="${3:-}"
	local fifo="${RUN}/verify-${label}.in"
	local peer_emoji
	local peer_numbers
	local cli_emoji=''
	local cli_emoji_line
	local cli_numbers
	local cli_started
	local pair
	local asked_started
	local verify_rc=0

	VERIFY_OUT="${RUN}/verify-${label}.out"
	mkfifo "${fifo}"
	exec {VERIFY_IN_FD}<>"${fifo}"
	asked_started="${SECONDS}"
	while :
	do
		# The binary itself in the background, so VERIFY_PID is its pid.
		HOME="${RUN}/home" XDG_CONFIG_HOME="${RUN}/home/.config" \
			"${BUILD}/clawtilla" -s "${RUN}/d.sock" matrix verify agent \
			"${PEER_MXID}" ${device:+"${device}"} --wait \
			< "${fifo}" > "${VERIFY_OUT}" 2>&1 &
		VERIFY_PID=$!

		until poll_peer '^REQUEST '
		do
			(( SECONDS - asked_started < VERIFY_DEADLINE )) ||
				fail "${label}: the peer was not asked within ${VERIFY_DEADLINE}s"
			kill -0 "${VERIFY_PID}" 2>/dev/null || break
		done
		[[ -z "${LINE}" ]] || break

		# The CLI ended before the peer was asked.  Only a channel still
		# coming up (an agent just restarted: its link can say it
		# verifies before its Matrix sync is up) is worth asking again.
		verify_rc=0
		wait "${VERIFY_PID}" || verify_rc=$?
		VERIFY_PID=''
		grep -qi 'not connected\|disconnected' "${VERIFY_OUT}" ||
			fail "${label}: matrix verify exited ${verify_rc} before asking: $(cat "${VERIFY_OUT}")"
		sleep 0.5
	done

	[[ "${LINE}" == *" ${kind}" ]] ||
		fail "${label}: wanted a ${kind} flow, the peer got: ${LINE}"
	expect "${VERIFY_DEADLINE}" '^SAS '
	peer_emoji="${LINE#SAS }"
	expect 10 '^DECIMALS '
	peer_numbers="${LINE#DECIMALS }"

	# The CLI prints the emoji as "  <e> <Name>   <e> <Name> ..." and the
	# numbers as "  Or compare the numbers: a b c".  Wait for both.
	cli_started="${SECONDS}"
	until grep -q 'Or compare the numbers:' "${VERIFY_OUT}" 2>/dev/null
	do
		kill -0 "${VERIFY_PID}" 2>/dev/null ||
			fail "matrix verify exited before showing the emoji"
		(( SECONDS - cli_started < VERIFY_DEADLINE )) ||
			fail "matrix verify showed no emoji within ${VERIFY_DEADLINE}s"
		sleep 0.2
	done
	cli_numbers="$(sed -n 's/^ *Or compare the numbers: //p' "${VERIFY_OUT}" | tail -n 1)"
	cli_emoji_line="$(grep -B 1 'Or compare the numbers:' "${VERIFY_OUT}" | head -n 1)"
	while IFS= read -r pair
	do
		pair="${pair#"${pair%%[![:space:]]*}"}"
		[[ -n "${pair}" ]] || continue
		cli_emoji+="${cli_emoji:+ }${pair%% *}"
	done <<<"${cli_emoji_line//   /$'\n'}"

	echo "${NAME}: ${label}: CLI  shows ${cli_emoji} / ${cli_numbers}"
	echo "${NAME}: ${label}: peer shows ${peer_emoji} / ${peer_numbers}"

	if [[ "${cli_emoji}" != "${peer_emoji}" || "${cli_numbers}" != "${peer_numbers}" ]]
	then
		printf 'n\n' >&"${VERIFY_IN_FD}"
		peer match
		fail "the two screens disagree: CLI '${cli_emoji}' '${cli_numbers}', peer '${peer_emoji}' '${peer_numbers}'"
	fi
	if [[ "${SABOTAGE}" == 'mismatch' ]]
	then
		peer mismatch
	else
		peer match
	fi
	printf 'y\n' >&"${VERIFY_IN_FD}"

	# Both ends must say verified: the peer's MAC check, and the CLI's exit.
	expect "${VERIFY_DEADLINE}" '^(VERIFIED|CANCELLED.*)$'
	[[ "${LINE}" == 'VERIFIED' ]] || fail "the peer's ${label} flow ended: ${LINE}"

	timeout "${VERIFY_DEADLINE}" tail --pid="${VERIFY_PID}" -f /dev/null ||
		fail "matrix verify did not exit within ${VERIFY_DEADLINE}s"
	wait "${VERIFY_PID}" || verify_rc=$?
	VERIFY_PID=''
	exec {VERIFY_IN_FD}>&-
	VERIFY_IN_FD=''
	[[ "${verify_rc}" -eq 0 ]] ||
		fail "matrix verify exited ${verify_rc}: $(tail -n 3 "${VERIFY_OUT}")"
	echo "${NAME}: ${label}: verified both ways ($(( SECONDS - STARTED ))s)"
}

# In the encrypted DM, with no device named: libreclaw asks in the
# smallest encrypted room the two share.
verify_flow room in-room

# One device named, under the strict default
# (encryption_verify_allow_plaintext: false): still in the room, since a
# to-device SAS is plaintext, but only that device's answer is taken.
verify_flow device in-room "${PEER_DEVICE}"

# To the device itself, by to-device messages (#603) -- what Element's
# "verify this session" does.  It needs plaintext verification messages
# allowed on the agent, which is read when the channel is built: a hand
# edit, a reload and a restart, the operator's own way.
yq -i '(.agents[] | select(.id == "agent") | .libreclaw.channels.matrix.encryption_verify_allow_plaintext) = true' \
	"${RUN}/clawtilla.yaml" || fail "editing clawtilla.yaml"
ctl 'config reload' config reload
ctl 'agent restart' agent restart agent
ready_started="${SECONDS}"
until timeout 10 "${BUILD}/clawtilla" -s "${RUN}/d.sock" matrix status agent \
	> "${RUN}/status.out" 2>&1 && grep -q '^can verify: *yes' "${RUN}/status.out"
do
	(( SECONDS - ready_started < JOIN_DEADLINE )) ||
		fail "the agent did not come back within ${JOIN_DEADLINE}s: $(cat "${RUN}/status.out")"
	sleep 0.5
done
verify_flow to-device to-device "${PEER_DEVICE}"

# ── 6. An encrypted message, and the agent's encrypted answer ─────────

nonce="$(secret 6)"
peer "send ping-${nonce} -- answer with the pong"
expect 30 '^SENT$'
expect "${ANSWER_DEADLINE}" "^RECV [01] .*pong-${nonce}"
[[ "${LINE}" == "RECV 1 "* ]] || fail "the agent's answer was not encrypted: ${LINE}"
echo "${NAME}: the agent answered '${LINE#RECV 1 }' encrypted ($(( SECONDS - STARTED ))s)"

# ── 7. A Matrix tool: the agent sends on its own (VENTURE #735, #738) ─

# clawtilla_matrix_send through the agent's own MCP server, the way its
# CLI calls it, with nothing in tools_targets.  Two calls:
#
#   a. to the peer by user id: the daemon lets it through because the
#      peer is in the agent's accept_invites_from, and libreclaw (0.44.2
#      and newer) finds the DM the peer opened -- the agent joined it on
#      an is_direct invite, which it now records in m.direct.  The send
#      must reach the peer encrypted, with an event id and matrix.sent.
#      Before #738 this answered no_dm and needed the DM's room id in
#      tools_targets; that is the regression this guards.
#   b. to a user nobody listed: refused by the daemon before anything is
#      sent, so accept_invites_from is a list, not a door left open.
#
# CLAWT_MATRIX_LIVE_SABOTAGE=no-invite-grant takes the peer out of
# accept_invites_from here, after the DM is joined, the operator's way
# (an edit and a reload): call a must then be refused and the test FAIL.

if [[ "${SABOTAGE}" == 'no-invite-grant' ]]
then
	yq -i "(.agents[] | select(.id == \"agent\") | .libreclaw.channels.matrix.accept_invites_from) = [\"@nobody:${SERVER_NAME}\"]" \
		"${RUN}/clawtilla.yaml" || fail "editing clawtilla.yaml"
	ctl 'config reload' config reload
fi

mkfifo "${RUN}/mcp.in"
exec {MCP_IN_FD}<>"${RUN}/mcp.in"
"${BUILD}/clawtilla-mcp-server" --agent agent --socket "${RUN}/d.sock" \
	--token-file "${RUN}/state/agents/agent/token" \
	< "${RUN}/mcp.in" > "${RUN}/mcp.out" 2> "${RUN}/mcp.err" &
MCP_PID=$!

# The answer to MCP request ${1}, into ANSWER.
mcp_answer () {
	local id="${1}"
	local started="${SECONDS}"

	until grep -q "\"id\":${id}," "${RUN}/mcp.out" 2>/dev/null
	do
		kill -0 "${MCP_PID}" 2>/dev/null || fail "the MCP server exited before answering ${id}"
		(( SECONDS - started < ANSWER_DEADLINE )) ||
			fail "MCP request ${id} was not answered within ${ANSWER_DEADLINE}s"
		sleep 0.2
	done
	ANSWER="$(grep "\"id\":${id}," "${RUN}/mcp.out")"
}

# a. By user id, allowed by accept_invites_from alone.
user_nonce="$(secret 6)"
printf '%s\n' \
	'{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"mx735","version":"1"}}}' \
	'{"jsonrpc":"2.0","method":"notifications/initialized"}' \
	"{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"clawtilla_matrix_send\",\"arguments\":{\"room\":\"${PEER_MXID}\",\"body\":\"user-${user_nonce}\"}}}" \
	>&"${MCP_IN_FD}"
mcp_answer 2
[[ "${ANSWER}" == *"is not one of the rooms or people"* ]] &&
	fail "the daemon refused the peer's user id, which should be in accept_invites_from: ${ANSWER}"
[[ "${ANSWER}" == *"no_dm"* ]] &&
	fail "libreclaw found no DM for the peer, who opened one the agent joined (VENTURE #738): ${ANSWER}"
[[ "${ANSWER}" == *'"isError":true'* ]] &&
	fail "sending to the peer by user id failed: ${ANSWER}"
[[ "${ANSWER}" == *event_id* ]] ||
	fail "clawtilla_matrix_send's answer has no event_id: ${ANSWER}"

expect "${ANSWER_DEADLINE}" "^RECV [01] .*user-${user_nonce}"
[[ "${LINE}" == "RECV 1 "* ]] || fail "the user-id send was not encrypted: ${LINE}"
# The event log is written behind the loop: a few seconds for it to land.
logged_started="${SECONDS}"
until cat "${RUN}/state/events/"*.ndjson 2>/dev/null | grep -q '"matrix.sent"'
do
	(( SECONDS - logged_started < 10 )) || fail "no matrix.sent in the event log"
	sleep 0.2
done
echo "${NAME}: by user id, through accept_invites_from alone: delivered encrypted into the peer's DM ($(( SECONDS - STARTED ))s)"

# b. A user nobody listed: refused before anything is sent.
printf '%s\n' \
	"{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"clawtilla_matrix_send\",\"arguments\":{\"room\":\"@stranger:${SERVER_NAME}\",\"body\":\"never\"}}}" \
	>&"${MCP_IN_FD}"
mcp_answer 3
[[ "${ANSWER}" == *'"isError":true'* && "${ANSWER}" == *"is not one of the rooms or people"* ]] ||
	fail "a user not in accept_invites_from was not refused by the daemon: ${ANSWER}"
echo "${NAME}: a user not in accept_invites_from is refused"

exec {MCP_IN_FD}>&-
MCP_IN_FD=''
kill "${MCP_PID}" 2>/dev/null || true
wait "${MCP_PID}" 2>/dev/null || true
MCP_PID=''

peer quit
echo "${NAME}: ok ($(( SECONDS - STARTED ))s)"
