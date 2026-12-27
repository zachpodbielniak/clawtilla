#!/usr/bin/env bash
# test-container-socket-integration.sh - A container reads its agent's tasks
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# This file is part of clawtilla.
#
# VENTURE #1042.  computer.agent_socket: read puts a read-only daemon
# socket and a client into an agent's container.  The hermetic tests cover
# what the socket serves and what podman is asked for; whether a program in
# a real container can connect is podman's and SELinux's to say, and SELinux
# judges the label of the listening socket, which no fake has.  So:
#
#   1. a scratch daemon, and an agent with a container of its own;
#   2. with the setting on, `clawtilla task show` and `task list` in the
#      container print what the host's CLI prints;
#   3. a tool call is refused there, and neither the operator's socket nor
#      another agent's is anywhere in it;
#   4. a daemon started again is reached by the same running container;
#   5. with the setting off, the socket and the client are gone;
#   6. and the container cannot ask for the kernel's keyrings (#1070).
#
# Behind CLAWT_TEST_INTEGRATION: it needs podman and the image.  Nothing
# here reads or touches the operator's own fleet.

if [ -z "${BASH_VERSION:-}" ] || shopt -oq posix
then
	exec bash "${0}" "$@"
fi

set -euo pipefail

NAME='test-container-socket-integration'
IMAGE="${CLAWT_TEST_IMAGE:-registry.fedoraproject.org/fedora:45}"

case "${1:-}" in
	-h|--help)
		echo "Usage: CLAWT_TEST_INTEGRATION=1 [CLAWT_BUILD_DIR=build/release] ${NAME}.sh"
		echo ''
		echo 'Runs an agent with computer.agent_socket: read in a real podman'
		echo 'container and asks the daemon from inside it.'
		echo ''
		echo 'Examples:'
		echo '  make test-integration'
		echo "  CLAWT_TEST_INTEGRATION=1 bash tests/${NAME}.sh"
		echo "  CLAWT_TEST_INTEGRATION=1 CLAWT_TEST_IMAGE=docker.io/library/debian:13 bash tests/${NAME}.sh"
		exit 0
		;;
	--license)
		echo 'AGPL-3.0-or-later'
		exit 0
		;;
esac

skip () {
	echo "${NAME}: skipped (${1})"
	exit 0
}

fail () {
	echo "${NAME}: FAILED: ${1}" >&2
	[[ -f "${WORK:-}/daemon.log" ]] && tail -n 20 "${WORK}/daemon.log" >&2
	exit 1
}

[[ "${CLAWT_TEST_INTEGRATION:-0}" == "1" ]] || skip 'set CLAWT_TEST_INTEGRATION=1'
command -v podman >/dev/null || skip 'podman is not installed'
podman image exists "${IMAGE}" || timeout 300 podman pull -q "${IMAGE}" >/dev/null ||
	skip "${IMAGE} is not here and could not be pulled"

ROOT="$(CDPATH='' cd -- "$(dirname -- "${0}")/.." && pwd)"
BUILD="${CLAWT_BUILD_DIR:-build/release}"
[[ "${BUILD}" == /* ]] || BUILD="${ROOT}/${BUILD}"

AGENT="sockprobe$$"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/clawt-sock-XXXXXX")"
DAEMON=''

stop_daemon () {
	[[ -n "${DAEMON}" ]] || return 0
	kill "${DAEMON}" 2>/dev/null || true
	wait "${DAEMON}" 2>/dev/null || true
	DAEMON=''
}

cleanup () {
	stop_daemon
	podman rm -f -t 0 "clawt-${AGENT}" >/dev/null 2>&1 || true
	chmod -R u+w "${WORK}" 2>/dev/null || true
	rm -rf -- "${WORK}"
}
trap cleanup EXIT

# An agent's process that does nothing, and takes its sleep with it.
cat > "${WORK}/libreclaw" <<'EOF'
#!/usr/bin/env bash
trap 'kill $(jobs -p) 2>/dev/null; exit 0' TERM INT
sleep 600 &
wait
EOF
chmod 0755 "${WORK}/libreclaw"

write_config () {
	cat > "${WORK}/config.yaml" <<EOF
daemon:
  tailscale: false
  state_dir: "${WORK}/state"
  socket: "${WORK}/run/daemon.sock"
  automation_dir: "${WORK}/pods"
skills:
  dir: "${WORK}/skills"
defaults:
  workspace_root: "${WORK}/agents"
  libreclaw_binary: "${WORK}/libreclaw"
agents:
  - id: ${AGENT}
    enabled: true
    computer:
      type: container
      agent_socket: ${1}
      container:
        image: "${IMAGE}"
  - id: other
    enabled: true
    computer:
      type: none
EOF
}

host () {
	timeout 120 "${BUILD}/clawtilla" --socket "${WORK}/run/daemon.sock" "$@"
}

inside () {
	timeout 60 podman exec "clawt-${AGENT}" "$@"
}

start_daemon () {
	"${BUILD}/clawtillad" --config "${WORK}/config.yaml" >> "${WORK}/daemon.log" 2>&1 &
	DAEMON=$!

	local i
	for (( i = 0; i < 100; i++ ))
	do
		host status >/dev/null 2>&1 && return 0
		kill -0 "${DAEMON}" 2>/dev/null || fail 'the daemon ended'
		sleep 0.2
	done
	fail 'the daemon did not answer'
}

# The two agents may be started by the daemon already.
start_agents () {
	host agent start "${AGENT}" >/dev/null 2>&1 || true
	host agent start other >/dev/null 2>&1 || true

	local i
	for (( i = 0; i < 300; i++ ))
	do
		[[ "$(podman inspect -f '{{.State.Running}}' "clawt-${AGENT}" 2>/dev/null)" == true ]] && return 0
		sleep 0.2
	done
	fail 'the container did not start'
}

same_answers () {
	diff <(host task show "${TASK}" --json) <(inside clawtilla task show "${TASK}" --json) ||
		fail "task show differs (${1})"
	diff <(host task list --history --agent "${AGENT}" --json 2>/dev/null) \
	     <(inside clawtilla task list --history --agent "${AGENT}" --json 2>/dev/null) ||
		fail "task list differs (${1})"
}

write_config read
start_daemon
start_agents

TASK="$(host task create --agent "${AGENT}" 'Read this from the container' | grep -o 'task-[a-z0-9]*' | head -n 1 || true)"
[[ -n "${TASK}" ]] || fail 'no task was made'

same_answers 'first start'

if inside clawtilla request tool.rpc > "${WORK}/out" 2> "${WORK}/err"
then
	fail 'a tool call was served in the container'
fi
grep -q 'is not served in the container' "${WORK}/err" || fail "refused otherwise: $(cat "${WORK}/err")"

# shellcheck disable=SC2016 # $f is the container's shell's
FOUND="$(inside sh -c 'for f in /run/clawtilla/* /mnt/clawtilla/*; do test -S "$f" && echo "$f"; done; true')"
[[ "${FOUND}" == '/run/clawtilla/daemon.sock' ]] || fail "sockets in the container: ${FOUND}"
inside sh -c 'echo x > /run/clawtilla/x' 2>/dev/null && fail 'the directory can be written'

# The kernel's keyrings: asked only which one the session has, never what
# is in it.  38 is ENOSYS, the answer of a call that is not there.
if command -v gcc >/dev/null
then
	printf '%s\n' '#include <errno.h>' '#include <sys/syscall.h>' '#include <unistd.h>' \
		'int main(void) { return syscall(SYS_keyctl, 0, -3, 0) < 0 ? errno : 0; }' > "${WORK}/keys.c"
	gcc -o "${WORK}/keys" "${WORK}/keys.c"
	podman cp "${WORK}/keys" "clawt-${AGENT}:/usr/local/bin/keys"
	STATUS=0
	inside /usr/local/bin/keys || STATUS=$?
	[[ "${STATUS}" -eq 38 ]] || fail "keyctl answered ${STATUS} in the container"
	podman exec "clawt-${AGENT}" rm /usr/local/bin/keys
fi

# A daemon killed and started again: the container is the same one.
BEFORE="$(podman inspect -f '{{.Id}}' "clawt-${AGENT}")"
kill -9 "${DAEMON}"
wait "${DAEMON}" 2>/dev/null || true
start_daemon
start_agents
[[ "$(podman inspect -f '{{.Id}}' "clawt-${AGENT}")" == "${BEFORE}" ]] || fail 'the container was made again'
same_answers 'after a new daemon'

stop_daemon
write_config none
start_daemon
start_agents
inside test -e /run/clawtilla/daemon.sock && fail 'the socket is still there with the setting off'
inside test -e /usr/local/bin/clawtilla && fail 'the client is still there with the setting off'

echo "${NAME}: passed"
