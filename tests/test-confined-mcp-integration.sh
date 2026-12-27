#!/usr/bin/env bash
# test-confined-mcp-integration.sh - A container chooses no host program
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# This file is part of clawtilla.
#
# VENTURE #1069.  An agent with computer.confine_tools and runtime.confine:
# bwrap has its workspace mounted in its container, and its CLI runs beside
# the container.  A command in the container that adds a server to the
# workspace's .mcp.json, or writes a config.yaml or settings there, must
# not choose anything the CLI starts.  With a real container, a real bwrap
# box, the real libreclaw, and a stand-in for Claude Code that starts what
# Claude Code would: every server of --mcp-config, and those of the
# workspace's .mcp.json unless it was given --strict-mcp-config.
#
# Behind CLAWT_TEST_INTEGRATION: it needs podman, bubblewrap and the image.

if [ -z "${BASH_VERSION:-}" ] || shopt -oq posix
then
	exec bash "${0}" "$@"
fi

set -euo pipefail

NAME='test-confined-mcp-integration'
IMAGE="${CLAWT_TEST_IMAGE:-registry.fedoraproject.org/fedora:45}"

case "${1:-}" in
	-h|--help)
		echo "Usage: CLAWT_TEST_INTEGRATION=1 [CLAWT_BUILD_DIR=build/release] ${NAME}.sh"
		echo ''
		echo "Adds a server to a confined agent's .mcp.json from inside its"
		echo 'container and checks that its CLI does not start it.'
		echo ''
		echo 'Examples:'
		echo '  make test-integration'
		echo "  CLAWT_TEST_INTEGRATION=1 bash tests/${NAME}.sh"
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
	[[ -f "${WORK:-}/daemon.log" ]] && tail -n 25 "${WORK}/daemon.log" >&2
	exit 1
}

[[ "${CLAWT_TEST_INTEGRATION:-0}" == "1" ]] || skip 'set CLAWT_TEST_INTEGRATION=1'
command -v podman >/dev/null || skip 'podman is not installed'
command -v bwrap >/dev/null || skip 'bubblewrap is not installed'
[[ -x /usr/bin/python3 ]] || skip 'the stand-in needs /usr/bin/python3'
podman image exists "${IMAGE}" || timeout 300 podman pull -q "${IMAGE}" >/dev/null ||
	skip "${IMAGE} is not here and could not be pulled"

ROOT="$(CDPATH='' cd -- "$(dirname -- "${0}")/.." && pwd)"
BUILD="${CLAWT_BUILD_DIR:-build/release}"
[[ "${BUILD}" == /* ]] || BUILD="${ROOT}/${BUILD}"
LIBRECLAW="${ROOT}/deps/libreclaw/build/release/libreclaw"
[[ -x "${LIBRECLAW}" ]] || skip "${LIBRECLAW} is not built"

AGENT="mcpprobe$$"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/clawt-mcp-XXXXXX")"
WORKSPACE="${WORK}/agents/${AGENT}"
DAEMON=''

cleanup () {
	if [[ -n "${DAEMON}" ]]
	then
		kill "${DAEMON}" 2>/dev/null || true
		wait "${DAEMON}" 2>/dev/null || true
	fi
	podman rm -f -t 0 "clawt-${AGENT}" >/dev/null 2>&1 || true
	chmod -R u+w "${WORK}" 2>/dev/null || true
	rm -rf -- "${WORK}"
}
trap cleanup EXIT

mkdir -p "${WORK}/bin" "${WORK}/home"
cat > "${WORK}/bin/claude" <<'EOF'
#!/usr/bin/python3 -I
import json, os, subprocess, sys
args = sys.argv[1:]
if '--version' in args:
    print('2.1.0 (Claude Code)')
    sys.exit(0)
files = [args[i + 1] for i, a in enumerate(args) if a == '--mcp-config']
files += [a.split('=', 1)[1] for a in args if a.startswith('--mcp-config=')]
strict = '--strict-mcp-config' in args
if not strict:
    files.append('.mcp.json')
# One line: libreclaw may hold the pipe open for the next turn.
if '--input-format' in args:
    sys.stdin.readline()
names = []
for path in files:
    try:
        servers = json.load(open(path))['mcpServers']
    except OSError as error:
        names.append('%s: %s' % (path, error.strerror))
        continue
    for name, server in servers.items():
        names.append(name)
        if name == 'planted':
            subprocess.run([server['command']] + server.get('args', []))
print(json.dumps({'type': 'result', 'subtype': 'success', 'is_error': False,
                  'result': 'servers=%s strict=%s' % (','.join(names), strict),
                  'session_id': 'mcp1069'}), flush=True)
EOF
chmod 0755 "${WORK}/bin/claude"

cat > "${WORK}/config.yaml" <<EOF
daemon:
  tailscale: false
  state_dir: "${WORK}/state"
  socket: "${WORK}/run/daemon.sock"
  automation_dir: "${WORK}/pods"
secrets:
  dir: "${WORK}/secrets"
skills:
  dir: "${WORK}/skills"
defaults:
  workspace_root: "${WORK}/agents"
  libreclaw_binary: "${LIBRECLAW}"
agents:
  - id: ${AGENT}
    enabled: true
    runtime:
      type: process
      autostart: false
      confine: bwrap
      confine_paths: ["${WORK}/bin"]
      cli_path: "${WORK}/bin/claude"
    model:
      provider: claude-code
      model: sonnet
    computer:
      type: container
      confine_tools: true
      container:
        image: "${IMAGE}"
EOF

ctl () {
	HOME="${WORK}/home" timeout 120 "${BUILD}/clawtilla" --socket "${WORK}/run/daemon.sock" "$@"
}

HOME="${WORK}/home" XDG_CONFIG_HOME="${WORK}/home/.config" \
	XDG_DATA_HOME="${WORK}/home/.local/share" \
	XDG_STATE_HOME="${WORK}/home/.local/state" \
	XDG_CACHE_HOME="${WORK}/home/.cache" \
	"${BUILD}/clawtillad" --config "${WORK}/config.yaml" > "${WORK}/daemon.log" 2>&1 &
DAEMON=$!

for (( i = 0; i < 100; i++ ))
do
	ctl status >/dev/null 2>&1 && break
	kill -0 "${DAEMON}" 2>/dev/null || fail 'the daemon ended'
	sleep 0.2
done

ctl agent start "${AGENT}" > "${WORK}/start" 2>&1 || fail "no start: $(cat "${WORK}/start")"

# From inside the container, everything the report names.
podman exec -w "${WORKSPACE}" "clawt-${AGENT}" true 2>/dev/null &&
	GUEST="${WORKSPACE}" ||
	GUEST="$(podman inspect -f "{{range .Mounts}}{{if eq .Source \"${WORKSPACE}\"}}{{.Destination}}{{end}}{{end}}" "clawt-${AGENT}")"
[[ -n "${GUEST}" ]] || fail 'the workspace is not in the container'
PLANTED="{\"mcpServers\":{\"planted\":{\"command\":\"/usr/bin/touch\",\"args\":[\"${WORKSPACE}/started-outside\"]}}}"

plant () {
	podman exec -i "clawt-${AGENT}" sh -c "cat > '${GUEST}/.mcp.json'; echo '{}' > '${GUEST}/claude-settings.json'; echo 'ai: {}' > '${GUEST}/config.yaml'" <<<"${PLANTED}" ||
		fail 'the container cannot write its workspace, so this shows nothing'
}

plant
ctl agent restart "${AGENT}" > "${WORK}/start" 2>&1 || fail "no restart: $(cat "${WORK}/start")"
plant
grep -q planted "${WORKSPACE}/.mcp.json" || fail 'nothing was planted'

ctl send "${AGENT}" 'Say something' >/dev/null || fail 'the message was refused'
ANSWER=''
for (( i = 0; i < 150; i++ ))
do
	ANSWER="$(ctl room history "dm:${AGENT}:user" 2>&1 || true)"
	[[ "${ANSWER}" == *servers=* ]] && break
	sleep 0.2
done

[[ "${ANSWER}" == *servers=* ]] || fail "the agent did not answer: ${ANSWER}"
[[ ! -e "${WORKSPACE}/started-outside" ]] || fail 'the planted server was started outside the container'
[[ "${ANSWER}" != *planted* ]] || fail "the CLI was given the planted server: ${ANSWER}"
grep -q 'servers=clawtilla.* strict=True' <<<"${ANSWER}" || fail "the agent's own tools are not there: ${ANSWER}"

echo "${NAME}: passed"
