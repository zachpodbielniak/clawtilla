/*
 * clawt-condition-leaves.c - The condition leaves that need a service
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * clawt-condition-eval.c registers a stub for each kind here, and
 * clawt_condition_register_service_leaves() replaces those stubs
 * through the same leaf table.  Nothing here walks a tree, keeps state
 * or decides a wake: each leaf validates its fields, asks the context
 * for one fact (or runs one command on the routine agent's own
 * computer), and compares.
 *
 * crispy runs a C snippet with crispy on the routine agent's own
 * computer, never in the daemon.  See eval_crispy() for why, and for
 * how a snippet that never returns is stopped.
 */

#include "clawtilla.h"
#include "wait/clawt-condition-private.h"
#include "wait/clawt-wait.h"
#include "integration/clawt-venture-query.h"

#include <string.h>

/* ── crispy ──────────────────────────────────────────────────────── */

/*
 * The largest inline snippet, in bytes.  It travels as one argv element
 * (`--inline=CODE`), and a check that needs more than this belongs in a
 * file in the workspace.
 */
#define CRISPY_CODE_MAX (16 * 1024)

/*
 * The longest a crispy check may be given, in seconds.  A worker thread
 * is held for the length of the check; this bounds how long one
 * routine can hold it, whatever its timeout says.
 */
#define CRISPY_TIMEOUT_MAX (300)

/*
 * How long after the TERM at the timeout the snippet is sent KILL, and
 * how much longer than that the daemon waits for the computer to say
 * so.  The second is only a backstop: the kill happens on the computer.
 */
#define CRISPY_KILL_AFTER_SECONDS (2)
#define CRISPY_EXEC_SLACK_SECONDS (10)

/* The message a snippet may add after true or false, in bytes. */
#define CRISPY_MESSAGE_MAX (1024)

static const gchar *const CRISPY_FIELDS[] = {
	"kind", "for", "code", "path", "args", "timeout", NULL
};

/*
 * A crispy leaf is `code` (an inline snippet, crispy -i) or `path` (a
 * file in the agent's workspace), never both.  `args` are the snippet's
 * argv.  The timeout is the one every leaf has, capped at
 * CRISPY_TIMEOUT_MAX.
 */
static gboolean
valid_crispy(
	JsonObject   *fields,
	const gchar  *path,
	GError      **error
){
	g_autoptr(GError) local = NULL;
	const gchar *code;
	const gchar *file;
	gboolean has_code;
	gboolean has_file;

	if (!clawt_condition_leaf_known(fields, path, CRISPY_FIELDS, error))
		return FALSE;

	has_code = json_object_has_member(fields, "code");
	has_file = json_object_has_member(fields, "path");

	if (has_code == has_file) {
		clawt_condition_leaf_fail(error, path, "code",
		                          "give exactly one of code and path");
		return FALSE;
	}

	if (has_code) {
		code = clawt_condition_leaf_need_string(fields, "code", path,
		                                        error);

		if (code == NULL)
			return FALSE;

		if (strlen(code) > CRISPY_CODE_MAX) {
			clawt_condition_leaf_fail(error, path, "code",
			                          "is longer than 16 KiB; put it in a "
			                          "file in the workspace and use path");
			return FALSE;
		}
	} else {
		g_autofree gchar *refusal = NULL;

		file = clawt_condition_leaf_need_string(fields, "path", path, error);

		if (file == NULL)
			return FALSE;

		refusal = clawt_wait_path_refusal(file);

		if (refusal != NULL) {
			clawt_condition_leaf_fail(error, path, "path", refusal);
			return FALSE;
		}
	}

	if (json_object_has_member(fields, "args")) {
		JsonNode *args = json_object_get_member(fields, "args");
		JsonArray *array;
		guint i;

		if (args == NULL || !JSON_NODE_HOLDS_ARRAY(args)) {
			clawt_condition_leaf_fail(error, path, "args",
			                          "must be a list of strings");
			return FALSE;
		}

		array = json_node_get_array(args);

		for (i = 0; i < json_array_get_length(array); i++) {
			JsonNode *element = json_array_get_element(array, i);

			if (element == NULL || !JSON_NODE_HOLDS_VALUE(element) ||
			    json_node_get_value_type(element) != G_TYPE_STRING) {
				clawt_condition_leaf_fail(error, path, "args",
				                          "must be a list of strings");
				return FALSE;
			}
		}
	}

	if (!clawt_condition_leaf_check_timeout(fields, path, &local)) {
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}

	if (clawt_condition_leaf_timeout(fields) > CRISPY_TIMEOUT_MAX) {
		clawt_condition_leaf_fail(error, path, "timeout",
		                          "must be at most 300 seconds for crispy");
		return FALSE;
	}

	return TRUE;
}

/*
 * Supervisor under timeout --kill-after.  The pod wrap
 * (clawt_daemon_condition_exec_argv) and the crispy argv both run this
 * text, so a command leaf and a crispy leaf reap the same way.
 *
 * Why a same-group TERM is not enough.  GNU timeout 9.x calls setpgid
 * on itself before it forks, and the command stays in that group.  It
 * does not put the command in a group of its own.  It signals the
 * group only when the deadline fires.  A setsid child has left the
 * group.  A child can ignore TERM.  An argv that is itself timeout
 * has already left the outer group before it starts the command, so
 * the command is not in the outer group either.  The shell execs
 * python3, and that process stays the supervisor: it forks the argv
 * and waits, so the deadline's TERM is handled now instead of being
 * deferred until the argv exits.
 *
 * python3 is required.  Without it the script prints
 * "python3 is not installed on this computer" and exits 127, which the
 * daemon turns into ERROR.  A shell cannot call prctl on itself, and a
 * helper that calls prctl and exits does not make the shell a
 * subreaper, so the old shell fallback was a setsid leak.  It is gone.
 *
 * Teardown, strongest first.
 *
 * A new pid namespace, when this process can make one.  unshare(NEWPID)
 * alone needs CAP_SYS_ADMIN and fails with EPERM in a default podman
 * agent container and in a default distrobox (rootless --privileged
 * still has no CAP_SYS_ADMIN for CLONE_NEWPID; distrobox also passes
 * --pid host).  A user namespace first, mapping this uid onto itself
 * and this gid onto itself, then NEWPID, works in both.  The creator
 * holds the full capability set in the new user namespace until it
 * execs, so NEWPID still succeeds when the euid is not 0.  The
 * command's reaper is pid 1 of that namespace.  When pid 1 exits, the
 * kernel disables new pids there and SIGKILLs every process in it,
 * including one that forked after the parent decided to return.
 * setgroups is denied, so supplementary groups cannot be changed.  id
 * shows an unmapped group as the overflow gid, and that group still
 * grants and denies access.  The uid and the gid stay what they were
 * outside.  A capability that has to hold in the parent user namespace
 * (a raw socket, a bind below 1024) does not hold inside.  Direct
 * NEWPID, when it works, keeps the uid and the groups without a user
 * namespace.  If that probe worked but this process's own
 * unshare(NEWPID) fails, the user-namespace path is tried next.
 * Returning there used to leave the command on the fallback.
 *
 *
 * When a pid namespace would be created, a probe forks before
 * unshare(NEWPID) and tries to mount a fresh proc on /proc, as
 * unshare -Urpf --mount-proc does.  A fork after that unshare would
 * be pid 1, and exiting would tear the namespace down, so the probe
 * cannot run there.  The probe runs in the same privilege context as
 * the unshare that would follow it: on the user-namespace path the
 * probe enters that user namespace and the parent does not, until the
 * probe says the mount works.  If the mount cannot be done, this
 * process does not enter a pid namespace and takes the subreaper and
 * cgroup path instead.  The leaf then sees a /proc that names its own
 * pid.  A proc mount that fails after the pid namespace was entered
 * refuses, rather than running the leaf against the inherited /proc.
 * With the mount, outside pids are not in /proc, and kill -0 on a pid
 * from a pidfile does not work.  On the user-namespace path, setuid
 * helpers such as sudo do not work: the helper must be owned by uid 0
 * and have the setuid bit, and the map does not make this process uid 0.
 *
 * Otherwise a child cgroup and cgroup.kill, if the mount is writable.
 * The directory is created under the supervisor cgroup read from
 * /proc/self/cgroup (the v2 line 0::/path), not under the cgroup root.
 * A directory at the root escapes the container limits when the cgroup
 * namespace is the host one.  After cgroup.kill, rmdir waits until
 * cgroup.events says populated 0, for about a second, and drains
 * zombies during that wait.  A directory that is still populated is
 * left in place: an immediate rmdir races EBUSY and leaks it.  A
 * default podman container mounts cgroup2 read-only (EROFS).  A
 * default distrobox user gets EPERM creating a child cgroup.  Neither
 * default takes this path.  The supervisor stays outside the cgroup, so
 * the kill does not take the supervisor down with the command.
 *
 * Otherwise a child subreaper (prctl 36) and a scan of /proc by PPid
 * in /proc/PID/status, not /proc/PID/stat.  An orphan the leaf leaves
 * is reparented here and, once it has exited, is a zombie until this
 * process waits for it.  Every scan drains waitpid(-1, WNOHANG) first,
 * and the direct child status is kept if that wait reaps it, so a
 * background helper that has already exited is not a false timeout.
 * TERM, then SIGKILL, repeated until two scans in a row see an empty
 * subtree, bounded by 1.2 seconds and 30 passes.  A fork after that
 * second empty scan escapes: the supervisor exits and does not look
 * again.  A scan that returns no pid list does not invent a kill
 * either.  On the cgroup path cgroup.kill has already run.  On the
 * pure fallback path anyone still alive is left, because there is no
 * list to signal.  Pids are signalled, never the group: this process
 * and timeout share the group.
 *
 * The deadline path exits 124.  A normal return exits with the
 * command's status only when the subtree is clear.  If the scan bound
 * expires with someone still alive, the exit is 124, not the command's
 * 0: the daemon's timeout ERROR, not a successful leaf.
 *
 * The fallback fails closed.  prctl 36 has to succeed, and prctl 37
 * (PR_GET_CHILD_SUBREAPER) has to read 1.  A set that returns 0 and
 * leaves the attribute unset is the same refusal.  /proc has to be
 * procfs (statfs magic PROC_SUPER_MAGIC, and /proc/self/stat names
 * this pid) before a scan is trusted.  A listdir error is not an empty
 * tree.  When the fallback cannot supervise it exits 126 and the last
 * line of stderr is "condition exec cannot supervise this command".
 * The daemon maps that sentence to ERROR only when it is the last
 * line.  The status is not 0 and it is not 124.  The sentence is
 * stderr, not stdout: the computer keeps the first 256 KiB of a
 * stream and drops the tail, so a sentence written after the command
 * on stdout is the part that is cut, and a bare 126 then looks like
 * the command.  The command stderr is discarded, so the sentence
 * stays the last line of the stream the daemon reads.
 *
 * The user-namespace setup used to os._exit(126) with an empty
 * stdout when the maps, the uid check or NEWPID failed after the
 * user namespace was entered.  A check that never ran then looked
 * like the command status.  That path writes "condition exec
 * cannot enter a pid namespace" as the last line of stderr and exits
 * 126, and the daemon maps that sentence to ERROR as well.
 */
const gchar *
clawt_condition_reap_script(void)
{
	return
		"if ! command -v python3 >/dev/null 2>&1; then\n"
		"printf '%s\\n' 'python3 is not installed on this computer'\n"
		"exit 127\n"
		"fi\n"
		"exec python3 -c '\n"
		"import ctypes, os, signal, sys, time\n"
		"\n"
		"libc = ctypes.CDLL(None, use_errno=True)\n"
		"libc.prctl.argtypes = [ctypes.c_int, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_ulong]\n"
		"libc.prctl.restype = ctypes.c_int\n"
		"libc.statfs.argtypes = [ctypes.c_char_p, ctypes.c_void_p]\n"
		"libc.statfs.restype = ctypes.c_int\n"
		"libc.unshare.argtypes = [ctypes.c_int]\n"
		"libc.unshare.restype = ctypes.c_int\n"
		"libc.mount.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_ulong, ctypes.c_void_p]\n"
		"libc.mount.restype = ctypes.c_int\n"
		"CLONE_NEWUSER = 0x10000000\n"
		"CLONE_NEWPID = 0x20000000\n"
		"CLONE_NEWNS = 0x20000\n"
		"MS_NOSUID = 2\n"
		"MS_NODEV = 4\n"
		"MS_NOEXEC = 8\n"
		"MS_REC = 16384\n"
		"MS_PRIVATE = 262144\n"
		"PR_SET_CHILD_SUBREAPER = 36\n"
		"PR_GET_CHILD_SUBREAPER = 37\n"
		"PROC_SUPER_MAGIC = 0x9fa0\n"
		"BOUND_SECONDS = 1.2\n"
		"BOUND_PASSES = 30\n"
		"SUPERVISE_SENTENCE = \"condition exec cannot supervise this command\"\n"
		"PIDNS_SENTENCE = \"condition exec cannot enter a pid namespace\"\n"
		"\n"
		"outside_uid = os.geteuid()\n"
		"outside_gid = os.getegid()\n"
		"pidns = False\n"
		"mount_ns = False\n"
		"cgroup_path = None\n"
		"child = 0\n"
		"reaped = False\n"
		"signaled = False\n"
		"child_status = None\n"
		"marker_fd = 2\n"
		"\n"
		"\n"
		"def env_on(name):\n"
		"    if os.environ.get(\"CLAWT_REAP_TEST\") != \"1\":\n"
		"        return False\n"
		"    return os.environ.get(name) == \"1\"\n"
		"\n"
		"\n"
		"def refuse(sentence):\n"
		"    # stderr, and last. The computer keeps the first 256 KiB of\n"
		"    # a stream and drops the tail, so a sentence after the\n"
		"    # command on stdout is the part that is cut. The command\n"
		"    # stderr is discarded, so this line stays at the end.\n"
		"    try:\n"
		"        os.write(marker_fd, (sentence + \"\\n\").encode())\n"
		"    except OSError:\n"
		"        pass\n"
		"    os._exit(126)\n"
		"\n"
		"\n"
		"def silence_command_stderr():\n"
		"    # The command must not write the marker stream. A large\n"
		"    # stderr would push the sentence past the prefix the\n"
		"    # computer keeps.\n"
		"    try:\n"
		"        if marker_fd != 2:\n"
		"            os.close(marker_fd)\n"
		"    except OSError:\n"
		"        pass\n"
		"    try:\n"
		"        null = os.open(\"/dev/null\", os.O_WRONLY)\n"
		"    except OSError:\n"
		"        return\n"
		"    try:\n"
		"        os.dup2(null, 2)\n"
		"    finally:\n"
		"        if null != 2:\n"
		"            os.close(null)\n"
		"\n"
		"\n"
		"def proc_is_real():\n"
		"    # A tmpfs over /proc, or a listdir that fails, must not look\n"
		"    # like an empty tree. PROC_SUPER_MAGIC and this pid in\n"
		"    # /proc/self/stat are the check. A test can force the failure.\n"
		"    if env_on(\"CLAWT_REAP_FAKE_PROC\"):\n"
		"        return False\n"
		"    if not os.path.isdir(\"/proc/self\"):\n"
		"        return False\n"
		"    raw = ctypes.create_string_buffer(256)\n"
		"    if libc.statfs(b\"/proc\", raw) != 0:\n"
		"        return False\n"
		"    magic = ctypes.c_long.from_buffer(raw).value\n"
		"    if magic != PROC_SUPER_MAGIC:\n"
		"        return False\n"
		"    try:\n"
		"        with open(\"/proc/self/stat\", \"rb\") as handle:\n"
		"            text = handle.read(64)\n"
		"    except OSError:\n"
		"        return False\n"
		"    piece = text.split(b\" \", 1)[0]\n"
		"    try:\n"
		"        return int(piece) == os.getpid()\n"
		"    except ValueError:\n"
		"        return False\n"
		"\n"
		"\n"
		"def write_text(path, text):\n"
		"    fd = os.open(path, os.O_WRONLY | os.O_TRUNC)\n"
		"    os.write(fd, text.encode())\n"
		"    os.close(fd)\n"
		"\n"
		"\n"
		"def wait_code(pid):\n"
		"    while True:\n"
		"        try:\n"
		"            wpid, st = os.waitpid(pid, 0)\n"
		"        except InterruptedError:\n"
		"            continue\n"
		"        except OSError:\n"
		"            return 1\n"
		"        if os.WIFEXITED(st):\n"
		"            return os.WEXITSTATUS(st)\n"
		"        return 1\n"
		"\n"
		"\n"
		"def try_direct_pid():\n"
		"    # Pretend the probe worked. The parent unshare is then skipped\n"
		"    # so a failure of that unshare still has to try the user\n"
		"    # namespace. Honoured only with CLAWT_REAP_TEST=1.\n"
		"    if env_on(\"CLAWT_REAP_SKIP_DIRECT_UNSHARE\"):\n"
		"        return True\n"
		"    probe = os.fork()\n"
		"    if probe == 0:\n"
		"        rc = libc.unshare(CLONE_NEWPID)\n"
		"        os._exit(0 if rc == 0 else 1)\n"
		"    return wait_code(probe) == 0\n"
		"\n"
		"\n"
		"def try_user_pid():\n"
		"    probe = os.fork()\n"
		"    if probe == 0:\n"
		"        if libc.unshare(CLONE_NEWUSER) != 0:\n"
		"            os._exit(1)\n"
		"        try:\n"
		"            write_text(\"/proc/self/setgroups\", \"deny\")\n"
		"            write_text(\"/proc/self/uid_map\", \"%d %d 1\\n\" % (outside_uid, outside_uid))\n"
		"            write_text(\"/proc/self/gid_map\", \"%d %d 1\\n\" % (outside_gid, outside_gid))\n"
		"        except OSError:\n"
		"            os._exit(1)\n"
		"        if libc.unshare(CLONE_NEWPID) != 0:\n"
		"            os._exit(1)\n"
		"        os._exit(0)\n"
		"    return wait_code(probe) == 0\n"
		"\n"
		"\n"
		"def probe_fresh_proc():\n"
		"    # Forked before unshare(CLONE_NEWPID). A fork after that\n"
		"    # unshare is pid 1, and its exit tears the namespace down,\n"
		"    # so the proc mount has to be tried here. Failure means do\n"
		"    # not enter a pid namespace: the leaf would be pid 2 and\n"
		"    # /proc/2 would be the outer pid 2. A test can force it.\n"
		"    if env_on(\"CLAWT_REAP_PROC_MOUNT_FAIL\"):\n"
		"        return False\n"
		"    probe = os.fork()\n"
		"    if probe == 0:\n"
		"        if libc.unshare(CLONE_NEWNS) != 0:\n"
		"            os._exit(1)\n"
		"        flags = MS_REC | MS_PRIVATE\n"
		"        if libc.mount(None, b\"/\", None, flags, None) != 0:\n"
		"            os._exit(1)\n"
		"        flags = MS_NOSUID | MS_NODEV | MS_NOEXEC\n"
		"        if libc.mount(b\"proc\", b\"/proc\", b\"proc\", flags, None) != 0:\n"
		"            os._exit(1)\n"
		"        os._exit(0)\n"
		"    return wait_code(probe) == 0\n"
		"\n"
		"\n"
		"def probe_fresh_proc_user():\n"
		"    # The user-namespace path privilege context. The parent\n"
		"    # stays out of that namespace when the mount is refused, so\n"
		"    # the subreaper path keeps the credentials it started with.\n"
		"    if env_on(\"CLAWT_REAP_PROC_MOUNT_FAIL\"):\n"
		"        return False\n"
		"    probe = os.fork()\n"
		"    if probe == 0:\n"
		"        if libc.unshare(CLONE_NEWUSER) != 0:\n"
		"            os._exit(1)\n"
		"        try:\n"
		"            write_text(\"/proc/self/setgroups\", \"deny\")\n"
		"            write_text(\"/proc/self/uid_map\", \"%d %d 1\\n\" % (outside_uid, outside_uid))\n"
		"            write_text(\"/proc/self/gid_map\", \"%d %d 1\\n\" % (outside_gid, outside_gid))\n"
		"        except OSError:\n"
		"            os._exit(1)\n"
		"        # A proc can only be mounted from inside a pid namespace\n"
		"        # this user namespace owns, as unshare -Urpf --mount-proc\n"
		"        # does: unshare NEWPID and NEWNS, and mount from the\n"
		"        # child, which is that namespace pid 1. Mounting before\n"
		"        # the NEWPID unshare is always refused (EPERM).\n"
		"        if libc.unshare(CLONE_NEWPID) != 0:\n"
		"            os._exit(1)\n"
		"        if libc.unshare(CLONE_NEWNS) != 0:\n"
		"            os._exit(1)\n"
		"        flags = MS_REC | MS_PRIVATE\n"
		"        if libc.mount(None, b\"/\", None, flags, None) != 0:\n"
		"            os._exit(1)\n"
		"        inner = os.fork()\n"
		"        if inner == 0:\n"
		"            flags = MS_NOSUID | MS_NODEV | MS_NOEXEC\n"
		"            if libc.mount(b\"proc\", b\"/proc\", b\"proc\", flags, None) != 0:\n"
		"                os._exit(1)\n"
		"            os._exit(0)\n"
		"        os._exit(wait_code(inner))\n"
		"    return wait_code(probe) == 0\n"
		"\n"
		"\n"
		"def enter_private_mount_ns():\n"
		"    # No fork. The next fork is pid 1 of the new pid namespace.\n"
		"    global mount_ns\n"
		"    if libc.unshare(CLONE_NEWNS) != 0:\n"
		"        return\n"
		"    flags = MS_REC | MS_PRIVATE\n"
		"    # NEWPID has already succeeded. A private mount that cannot\n"
		"    # be made is the pid-namespace refusal, not the supervise one.\n"
		"    if libc.mount(None, b\"/\", None, flags, None) != 0:\n"
		"        refuse(PIDNS_SENTENCE)\n"
		"    mount_ns = True\n"
		"\n"
		"\n"
		"def mount_fresh_proc():\n"
		"    flags = MS_NOSUID | MS_NODEV | MS_NOEXEC\n"
		"    if libc.mount(b\"proc\", b\"/proc\", b\"proc\", flags, None) != 0:\n"
		"        return False\n"
		"    return True\n"
		"\n"
		"\n"
		"def enable_pidns():\n"
		"    global pidns\n"
		"    # Maps, uid check or NEWPID failed after the user namespace\n"
		"    # was entered. A bare 126 used to look like the command.\n"
		"    if env_on(\"CLAWT_REAP_PIDNS_SETUP_FAIL\"):\n"
		"        if libc.unshare(CLONE_NEWUSER) != 0:\n"
		"            refuse(PIDNS_SENTENCE)\n"
		"        refuse(PIDNS_SENTENCE)\n"
		"    if try_direct_pid():\n"
		"        skipped = env_on(\"CLAWT_REAP_SKIP_DIRECT_UNSHARE\")\n"
		"        if not skipped:\n"
		"            # No fresh proc: do not enter the pid namespace.\n"
		"            if not probe_fresh_proc():\n"
		"                return False\n"
		"            if libc.unshare(CLONE_NEWPID) == 0:\n"
		"                pidns = True\n"
		"                enter_private_mount_ns()\n"
		"                return True\n"
		"            # Parent unshare failed. Try the user namespace.\n"
		"    if not try_user_pid():\n"
		"        return False\n"
		"    # Probe in a user namespace before this process enters one.\n"
		"    if not probe_fresh_proc_user():\n"
		"        return False\n"
		"    if libc.unshare(CLONE_NEWUSER) != 0:\n"
		"        return False\n"
		"    try:\n"
		"        write_text(\"/proc/self/setgroups\", \"deny\")\n"
		"        write_text(\"/proc/self/uid_map\", \"%d %d 1\\n\" % (outside_uid, outside_uid))\n"
		"        write_text(\"/proc/self/gid_map\", \"%d %d 1\\n\" % (outside_gid, outside_gid))\n"
		"    except OSError:\n"
		"        refuse(PIDNS_SENTENCE)\n"
		"    if os.geteuid() != outside_uid or os.getegid() != outside_gid:\n"
		"        refuse(PIDNS_SENTENCE)\n"
		"    if libc.unshare(CLONE_NEWPID) != 0:\n"
		"        refuse(PIDNS_SENTENCE)\n"
		"    pidns = True\n"
		"    enter_private_mount_ns()\n"
		"    return True\n"
		"\n"
		"\n"
		"def own_cgroup_dir():\n"
		"    # v2 line is 0::/path. The cgroup root is the host root when\n"
		"    # the cgroup namespace is the host one, so a child there\n"
		"    # escapes this container limits.\n"
		"    chosen = None\n"
		"    try:\n"
		"        with open(\"/proc/self/cgroup\", \"rb\") as handle:\n"
		"            for line in handle:\n"
		"                if line.startswith(b\"0::\"):\n"
		"                    chosen = os.fsdecode(line[3:].strip())\n"
		"                    break\n"
		"    except OSError:\n"
		"        return None\n"
		"    if chosen is None:\n"
		"        return None\n"
		"    if chosen == \"\" or chosen == \"/\":\n"
		"        return \"/sys/fs/cgroup\"\n"
		"    if not chosen.startswith(\"/\"):\n"
		"        chosen = \"/\" + chosen\n"
		"    return \"/sys/fs/cgroup\" + chosen\n"
		"\n"
		"\n"
		"def try_cgroup():\n"
		"    global cgroup_path\n"
		"    base = own_cgroup_dir()\n"
		"    if base is None:\n"
		"        return False\n"
		"    path = base + \"/clawt-reap-%d\" % os.getpid()\n"
		"    try:\n"
		"        os.mkdir(path)\n"
		"    except OSError:\n"
		"        return False\n"
		"    kill_file = path + \"/cgroup.kill\"\n"
		"    if not os.path.exists(kill_file):\n"
		"        try:\n"
		"            os.rmdir(path)\n"
		"        except OSError:\n"
		"            pass\n"
		"        return False\n"
		"    try:\n"
		"        fd = os.open(kill_file, os.O_WRONLY)\n"
		"        os.close(fd)\n"
		"    except OSError:\n"
		"        try:\n"
		"            os.rmdir(path)\n"
		"        except OSError:\n"
		"            pass\n"
		"        return False\n"
		"    cgroup_path = path\n"
		"    return True\n"
		"\n"
		"\n"
		"def drain_zombies():\n"
		"    # Orphans a leaf leaves behind are reparented here, because\n"
		"    # this process is the subreaper, and only the direct child is\n"
		"    # waited for above. A zombie still has a /proc entry, so a\n"
		"    # scan would count it and the two empty passes would never\n"
		"    # come. Drain every exited child first. The direct child\n"
		"    # status is kept when this wait reaps it.\n"
		"    global reaped, child_status\n"
		"    while True:\n"
		"        try:\n"
		"            wpid, st = os.waitpid(-1, os.WNOHANG)\n"
		"        except InterruptedError:\n"
		"            continue\n"
		"        except OSError:\n"
		"            return\n"
		"        if wpid == 0:\n"
		"            return\n"
		"        if child > 0 and wpid == child:\n"
		"            reaped = True\n"
		"            child_status = st\n"
		"\n"
		"\n"
		"def read_ppid(pid):\n"
		"    # None: the process is gone. The kernel says so at the open\n"
		"    # (ENOENT) or, when it was reaped after the open, at the read\n"
		"    # (ESRCH), so both are inside the try. Any process on the\n"
		"    # machine can go between the two, and a traceback here lost\n"
		"    # the command status. Bytes, because a process may put any\n"
		"    # byte in its own name, which is the first line of the file.\n"
		"    try:\n"
		"        with open(\"/proc/%d/status\" % pid, \"rb\") as handle:\n"
		"            for line in handle:\n"
		"                if line.startswith(b\"PPid:\"):\n"
		"                    return int(line.split()[1])\n"
		"    except OSError:\n"
		"        pass\n"
		"    return None\n"
		"\n"
		"\n"
		"def is_descendant(pid, root):\n"
		"    guard = 0\n"
		"    while guard < 40:\n"
		"        ppid = read_ppid(pid)\n"
		"        if ppid is None:\n"
		"            return False\n"
		"        if ppid == root:\n"
		"            return True\n"
		"        if ppid == 0 or ppid == 1:\n"
		"            return False\n"
		"        pid = ppid\n"
		"        guard = guard + 1\n"
		"    return False\n"
		"\n"
		"\n"
		"def descendants(root):\n"
		"    # None means the scan cannot be trusted. An empty list means\n"
		"    # the subtree is clear. A listdir error used to be the empty\n"
		"    # list, which is a false clear.\n"
		"    drain_zombies()\n"
		"    if env_on(\"CLAWT_REAP_LISTDIR_FAIL\"):\n"
		"        return None\n"
		"    try:\n"
		"        names = os.listdir(\"/proc\")\n"
		"    except OSError:\n"
		"        return None\n"
		"    found = []\n"
		"    for name in names:\n"
		"        if not name.isdigit():\n"
		"            continue\n"
		"        pid = int(name)\n"
		"        if pid == root:\n"
		"            continue\n"
		"        if not reaped and pid == child:\n"
		"            continue\n"
		"        if is_descendant(pid, root):\n"
		"            found.append(pid)\n"
		"    return found\n"
		"\n"
		"\n"
		"def signal_pids(pids, sig):\n"
		"    for pid in pids:\n"
		"        try:\n"
		"            os.kill(pid, sig)\n"
		"        except OSError:\n"
		"            pass\n"
		"\n"
		"\n"
		"def reap_fallback(root):\n"
		"    # TERM, then KILL, until two scans in a row see an empty subtree.\n"
		"    # A fork after that second empty scan escapes: this process exits\n"
		"    # and does not look again. The bound is inside timeout kill-after.\n"
		"    # None from a scan is not an empty tree. There is no pid list,\n"
		"    # so this function does not invent a kill. cgroup.kill, when a\n"
		"    # cgroup exists, has already run. On the pure fallback path\n"
		"    # anyone still alive is left.\n"
		"    if not proc_is_real():\n"
		"        return None\n"
		"    deadline = time.monotonic() + BOUND_SECONDS\n"
		"    passes = 0\n"
		"    empty = 0\n"
		"    while passes < BOUND_PASSES and time.monotonic() < deadline:\n"
		"        found = descendants(root)\n"
		"        passes = passes + 1\n"
		"        if found is None:\n"
		"            return None\n"
		"        if not found:\n"
		"            empty = empty + 1\n"
		"            if empty >= 2:\n"
		"                return True\n"
		"            time.sleep(0.05)\n"
		"            continue\n"
		"        empty = 0\n"
		"        signal_pids(found, signal.SIGTERM)\n"
		"        time.sleep(0.05)\n"
		"        killed = descendants(root)\n"
		"        if killed is None:\n"
		"            return None\n"
		"        signal_pids(killed, signal.SIGKILL)\n"
		"        time.sleep(0.05)\n"
		"    killed = descendants(root)\n"
		"    if killed is None:\n"
		"        return None\n"
		"    signal_pids(killed, signal.SIGKILL)\n"
		"    time.sleep(0.05)\n"
		"    killed = descendants(root)\n"
		"    if killed is None:\n"
		"        return None\n"
		"    if killed:\n"
		"        return False\n"
		"    time.sleep(0.05)\n"
		"    killed = descendants(root)\n"
		"    if killed is None:\n"
		"        return None\n"
		"    return not killed\n"
		"\n"
		"\n"
		"def finish_child(do_kill):\n"
		"    global reaped\n"
		"    if child <= 0 or reaped:\n"
		"        return\n"
		"    if do_kill:\n"
		"        try:\n"
		"            os.kill(child, signal.SIGKILL)\n"
		"        except OSError:\n"
		"            pass\n"
		"    while True:\n"
		"        try:\n"
		"            os.waitpid(child, 0)\n"
		"            reaped = True\n"
		"            return\n"
		"        except InterruptedError:\n"
		"            continue\n"
		"        except OSError:\n"
		"            reaped = True\n"
		"            return\n"
		"\n"
		"\n"
		"def cgroup_is_empty():\n"
		"    # The read can fail as well as the open (ENODEV, once the\n"
		"    # directory is gone), so both are inside the try.\n"
		"    try:\n"
		"        with open(cgroup_path + \"/cgroup.events\") as handle:\n"
		"            for line in handle:\n"
		"                if line.startswith(\"populated \"):\n"
		"                    parts = line.split()\n"
		"                    if len(parts) < 2:\n"
		"                        return False\n"
		"                    return parts[1] == \"0\"\n"
		"    except OSError:\n"
		"        pass\n"
		"    return False\n"
		"\n"
		"\n"
		"def cgroup_kill():\n"
		"    if cgroup_path is None:\n"
		"        return\n"
		"    try:\n"
		"        write_text(cgroup_path + \"/cgroup.kill\", \"1\")\n"
		"    except OSError:\n"
		"        pass\n"
		"    # populated stays 1 while a zombie is still a member. Drain,\n"
		"    # then wait about a second for populated 0. Still populated\n"
		"    # means leave the directory: rmdir would fail EBUSY and leak.\n"
		"    deadline = time.monotonic() + 1.0\n"
		"    while True:\n"
		"        drain_zombies()\n"
		"        if cgroup_is_empty():\n"
		"            break\n"
		"        if time.monotonic() >= deadline:\n"
		"            return\n"
		"        time.sleep(0.05)\n"
		"    try:\n"
		"        os.rmdir(cgroup_path)\n"
		"    except OSError:\n"
		"        pass\n"
		"\n"
		"\n"
		"def on_term(signum, frame):\n"
		"    global signaled\n"
		"    signaled = True\n"
		"    signal.signal(signal.SIGTERM, signal.SIG_IGN)\n"
		"    if pidns:\n"
		"        finish_child(True)\n"
		"    else:\n"
		"        finish_child(True)\n"
		"        # cgroup.kill first. A scan that returns None has no pid\n"
		"        # list, and this path does not invent one.\n"
		"        cgroup_kill()\n"
		"        reap_fallback(os.getpid())\n"
		"    os._exit(124)\n"
		"\n"
		"\n"
		"def run_as_pid1():\n"
		"    signal.signal(signal.SIGTERM, signal.SIG_DFL)\n"
		"    # The probe said this mount works. If it does not, pid 1\n"
		"    # must not exec: the leaf would be pid 2 against the outer\n"
		"    # /proc. No mount namespace means the mount would land on\n"
		"    # the shared tree, so that is a refusal too.\n"
		"    if not mount_ns or not mount_fresh_proc():\n"
		"        refuse(PIDNS_SENTENCE)\n"
		"    try:\n"
		"        command = os.fork()\n"
		"    except OSError:\n"
		"        os._exit(1)\n"
		"    if command == 0:\n"
		"        signal.signal(signal.SIGTERM, signal.SIG_DFL)\n"
		"        silence_command_stderr()\n"
		"        try:\n"
		"            os.execvp(sys.argv[1], sys.argv[1:])\n"
		"        except OSError:\n"
		"            os._exit(127)\n"
		"    while True:\n"
		"        try:\n"
		"            wpid, st = os.waitpid(command, 0)\n"
		"            break\n"
		"        except InterruptedError:\n"
		"            continue\n"
		"        except OSError:\n"
		"            os._exit(1)\n"
		"    if os.WIFEXITED(st):\n"
		"        os._exit(os.WEXITSTATUS(st))\n"
		"    if os.WIFSIGNALED(st):\n"
		"        os._exit(128 + os.WTERMSIG(st))\n"
		"    os._exit(1)\n"
		"\n"
		"\n"
		"def main():\n"
		"    global marker_fd, child, reaped, signaled, child_status\n"
		"    # Dup before any refuse. The command child closes this and\n"
		"    # points its own fd 2 at /dev/null.\n"
		"    try:\n"
		"        marker_fd = os.dup(2)\n"
		"    except OSError:\n"
		"        marker_fd = 2\n"
		"    enable_pidns()\n"
		"    if not pidns:\n"
		"        # Fail closed before the command. A refused prctl lets a\n"
		"        # setsid orphan reparent to init, and a scan then looks clear.\n"
		"        if not proc_is_real():\n"
		"            refuse(SUPERVISE_SENTENCE)\n"
		"        prctl_rc = -1\n"
		"        if not env_on(\"CLAWT_REAP_PRCTL_FAIL\"):\n"
		"            prctl_rc = libc.prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0)\n"
		"        if prctl_rc != 0:\n"
		"            refuse(SUPERVISE_SENTENCE)\n"
		"        # A seccomp filter can return 0 for the set and leave\n"
		"        # the attribute unset. The get has to read 1. A test\n"
		"        # can force the readback to look unset.\n"
		"        got = ctypes.c_int(0)\n"
		"        get_rc = libc.prctl(\n"
		"            PR_GET_CHILD_SUBREAPER, ctypes.addressof(got), 0, 0, 0)\n"
		"        if env_on(\"CLAWT_REAP_SUBREAPER_LIE\"):\n"
		"            got.value = 0\n"
		"        if get_rc != 0 or got.value != 1:\n"
		"            refuse(SUPERVISE_SENTENCE)\n"
		"        try_cgroup()\n"
		"    signal.signal(signal.SIGTERM, on_term)\n"
		"    if len(sys.argv) < 2:\n"
		"        os._exit(0)\n"
		"    try:\n"
		"        child = os.fork()\n"
		"    except OSError:\n"
		"        os._exit(1)\n"
		"    if child == 0:\n"
		"        if pidns:\n"
		"            run_as_pid1()\n"
		"        signal.signal(signal.SIGTERM, signal.SIG_DFL)\n"
		"        if cgroup_path is not None:\n"
		"            try:\n"
		"                write_text(cgroup_path + \"/cgroup.procs\", \"0\")\n"
		"            except OSError:\n"
		"                pass\n"
		"        silence_command_stderr()\n"
		"        try:\n"
		"            os.execvp(sys.argv[1], sys.argv[1:])\n"
		"        except OSError:\n"
		"            os._exit(127)\n"
		"    while True:\n"
		"        try:\n"
		"            wpid, st = os.waitpid(child, 0)\n"
		"            break\n"
		"        except InterruptedError:\n"
		"            continue\n"
		"        except OSError:\n"
		"            if child_status is None:\n"
		"                os._exit(1)\n"
		"            st = child_status\n"
		"            break\n"
		"    reaped = True\n"
		"    child_status = st\n"
		"    if signaled:\n"
		"        os._exit(124)\n"
		"    cleared = True\n"
		"    if not pidns:\n"
		"        # cgroup.kill has already run before a None scan refuses.\n"
		"        # None means there is no pid list to signal.\n"
		"        cgroup_kill()\n"
		"        cleared = reap_fallback(os.getpid())\n"
		"    if cleared is None:\n"
		"        refuse(SUPERVISE_SENTENCE)\n"
		"    if signaled or not cleared:\n"
		"        os._exit(124)\n"
		"    if os.WIFEXITED(st):\n"
		"        os._exit(os.WEXITSTATUS(st))\n"
		"    if os.WIFSIGNALED(st):\n"
		"        os._exit(128 + os.WTERMSIG(st))\n"
		"    os._exit(1)\n"
		"\n"
		"\n"
		"main()\n"
		"' \"$@\"\n";
}

/*
 * The argv a crispy leaf runs, on the agent's computer:
 *
 *   timeout --kill-after=2 N bash -c SUPERVISOR bash \
 *       crispy --no-config --inline=CODE -- ARGS...
 *   timeout --kill-after=2 N bash -c SUPERVISOR bash \
 *       crispy --no-config -- PATH ARGS...
 *
 * `timeout` is there because the kill has to happen on the computer.
 * A container's or a distrobox's exec is a pod-bridge call that runs to
 * completion; the daemon's deadline only stops *waiting* for it, so a
 * snippet that loops would keep running in the container, and keep a
 * bridge thread, for ever.  GNU timeout 9.x calls setpgid on itself
 * before it forks, and the command stays in that group.  It signals
 * the group at N seconds, and only then.  That misses a setsid child,
 * a child that ignores TERM, and a snippet that starts its own
 * timeout: that inner timeout leaves the outer group before it forks,
 * so the command is not in the outer group.  It does not move the
 * command.  SUPERVISOR is clawt_condition_reap_script():
 * it enters a pid namespace when it can, and otherwise SIGKILLs every
 * descendant on that TERM and again when the snippet returns.  Without
 * python3 it exits 127 and names the missing interpreter.
 *
 * `--inline=CODE` is one argument, and `--` ends crispy's options, so
 * neither a snippet nor an argument nor a path that starts with `-` is
 * read as one of crispy's flags.  `--no-config` keeps the check from
 * depending on whatever crispy config the computer happens to have.
 */
GPtrArray *
clawt_condition_crispy_argv(
	JsonObject *fields,
	guint       timeout
){
	GPtrArray *argv = g_ptr_array_new_with_free_func(g_free);

	g_ptr_array_add(argv, g_strdup("timeout"));
	g_ptr_array_add(argv, g_strdup_printf("--kill-after=%u",
	                                      (guint)CRISPY_KILL_AFTER_SECONDS));
	g_ptr_array_add(argv, g_strdup_printf("%u", timeout));
	g_ptr_array_add(argv, g_strdup("bash"));
	g_ptr_array_add(argv, g_strdup("-c"));
	g_ptr_array_add(argv, g_strdup(clawt_condition_reap_script()));
	g_ptr_array_add(argv, g_strdup("bash"));
	g_ptr_array_add(argv, g_strdup("crispy"));
	g_ptr_array_add(argv, g_strdup("--no-config"));

	if (json_object_has_member(fields, "code")) {
		g_ptr_array_add(argv, g_strconcat(
			"--inline=", json_object_get_string_member(fields, "code"),
			NULL));
		g_ptr_array_add(argv, g_strdup("--"));
	} else {
		g_ptr_array_add(argv, g_strdup("--"));
		g_ptr_array_add(argv, g_strdup(
			json_object_get_string_member(fields, "path")));
	}

	if (json_object_has_member(fields, "args")) {
		JsonArray *args = json_node_get_array(
			json_object_get_member(fields, "args"));
		guint i;

		for (i = 0; i < json_array_get_length(args); i++)
			g_ptr_array_add(argv, g_strdup(
				json_array_get_string_element(args, i)));
	}

	g_ptr_array_add(argv, NULL);

	return argv;
}

/*
 * What the snippet answered.  Its last non-empty line of stdout starts
 * with `true` or `false`; anything after that word, trimmed, is the
 * message.  Nothing else is an answer: a snippet that printed neither
 * has not said whether the condition holds.
 */
static gboolean
crispy_answer(
	const gchar           *stdout_text,
	ClawtConditionResult  *out_result,
	gchar                **out_message
){
	g_auto(GStrv) lines = NULL;
	const gchar *last = NULL;
	const gchar *rest;
	gint i;

	*out_message = NULL;

	if (stdout_text == NULL)
		return FALSE;

	lines = g_strsplit(stdout_text, "\n", -1);

	for (i = (gint)g_strv_length(lines) - 1; i >= 0; i--) {
		g_strstrip(lines[i]);

		if (lines[i][0] != '\0') {
			last = lines[i];
			break;
		}
	}

	if (last == NULL)
		return FALSE;

	if (g_str_has_prefix(last, "true")) {
		*out_result = CLAWT_CONDITION_TRUE;
		rest = last + strlen("true");
	} else if (g_str_has_prefix(last, "false")) {
		*out_result = CLAWT_CONDITION_FALSE;
		rest = last + strlen("false");
	} else {
		return FALSE;
	}

	/* `trueish` is not true: the word has to end there. */
	if (*rest != '\0' && !g_ascii_isspace(*rest) && *rest != ':')
		return FALSE;

	if (*rest == ':')
		rest++;

	while (*rest != '\0' && g_ascii_isspace(*rest))
		rest++;

	if (*rest != '\0')
		*out_message = clawt_condition_leaf_cap_text(rest,
		                                             CRISPY_MESSAGE_MAX);

	return TRUE;
}

/*
 * A crispy check, on the routine agent's own computer.
 *
 * Why a child process there and not crispy in the daemon: crispy
 * compiles the snippet to a shared object and runs its main() in the
 * process that loaded it.  In the daemon that is the agent's code in
 * the daemon's address space, beside every agent's credentials, with
 * no way to stop a loop short of killing the daemon.  On the agent's
 * computer it is a process the computer's own confinement holds, the
 * same as the agent's own commands and the command leaf, and a process
 * can be killed.
 *
 * The computer has to be one that does not share the daemon's files.
 * A snippet is native code, which argument checks cannot see into, so
 * a host computer counts only under bwrap, and a distrobox (which
 * shares the operator's home) not at all.  The daemon answers which
 * computers count (the `crispy_host` fact); no computer is ERROR.
 *
 * ERROR, never FALSE, for: a computer that does not count, crispy or
 * timeout missing (127), a snippet that does not compile or returns
 * non-zero (crispy exits with main()'s value, and 1 for its own
 * failures, so the two cannot be told apart), the timeout (124, or 137
 * after the KILL), and stdout that is not an answer.
 */
static void
eval_crispy(
	ClawtConditionContext *ctx,
	JsonObject            *fields,
	const gchar           *path,
	JsonObject            *prior,
	JsonObject            *out_leaf,
	JsonObject            *out_prior
){
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) host = NULL;
	g_autoptr(GPtrArray) argv = NULL;
	g_autoptr(JsonObject) value = NULL;
	g_autofree gchar *stdout_text = NULL;
	g_autofree gchar *capped = NULL;
	g_autofree gchar *message = NULL;
	ClawtConditionResult answer = CLAWT_CONDITION_ERROR;
	gint exit_status = -1;
	guint timeout;

	(void)path;
	(void)prior;
	(void)out_prior;

	host = clawt_condition_leaf_ask(ctx, "crispy_host", fields, &error);

	if (host == NULL) {
		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		                         error != NULL ? error->message
		                                       : "the computer was not read",
		                         NULL);
		return;
	}

	if (!json_object_has_member(host, "isolated") ||
	    !json_object_get_boolean_member(host, "isolated")) {
		const gchar *why = json_object_has_member(host, "reason")
		                   ? json_object_get_string_member(host, "reason")
		                   : NULL;

		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		                         why != NULL ? why
		                                     : "crispy needs a computer that "
		                                       "does not share the daemon's "
		                                       "files",
		                         NULL);
		return;
	}

	timeout = clawt_condition_leaf_timeout(fields);

	if (timeout > CRISPY_TIMEOUT_MAX)
		timeout = CRISPY_TIMEOUT_MAX;

	argv = clawt_condition_crispy_argv(fields, timeout);

	/*
	 * TRUE: crispy_argv() already built timeout --kill-after.  The
	 * daemon must not put a second one round it.
	 */
	if (!clawt_condition_leaf_run(ctx, (const gchar *const *)argv->pdata,
	                              timeout + CRISPY_KILL_AFTER_SECONDS +
	                                  CRISPY_EXEC_SLACK_SECONDS,
	                              TRUE, &exit_status, &stdout_text,
	                              &error)) {
		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		                         error != NULL ? error->message
		                                       : "crispy did not run",
		                         NULL);
		return;
	}

	value = json_object_new();
	capped = clawt_condition_leaf_cap_text(stdout_text,
	                                       CLAWT_CONDITION_STDOUT_CAP);
	json_object_set_int_member(value, "exit", exit_status);
	json_object_set_string_member(value, "stdout", capped);

	if (exit_status == 124 || exit_status == 128 + 9) {
		g_autofree gchar *why = g_strdup_printf(
			"the snippet ran past its %u-second timeout and was killed",
			timeout);

		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR, why,
		                         g_steal_pointer(&value));
		return;
	}

	if (exit_status == 127) {
		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		                         "crispy (or timeout) is not installed on "
		                         "this computer",
		                         g_steal_pointer(&value));
		return;
	}

	if (exit_status != 0) {
		g_autofree gchar *why = g_strdup_printf(
			"crispy exited %d: the snippet did not compile, or it returned "
			"non-zero", exit_status);

		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR, why,
		                         g_steal_pointer(&value));
		return;
	}

	if (!crispy_answer(stdout_text, &answer, &message)) {
		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		                         "the snippet's last line of output did not "
		                         "start with true or false",
		                         g_steal_pointer(&value));
		return;
	}

	if (message != NULL)
		json_object_set_string_member(value, "message", message);

	clawt_condition_leaf_set(out_leaf, answer, NULL, g_steal_pointer(&value));
}

/* ── venture ─────────────────────────────────────────────────────── */

/* The longest LQL filter a venture leaf may carry, in bytes. */
#define VENTURE_Q_MAX (4 * 1024)

/* The longest a VENTURE read may take, in seconds. */
#define VENTURE_TIMEOUT_MAX (120)

static const gchar *const VENTURE_FIELDS[] = {
	"kind", "for", "type", "filter", "q", "older_than", "count", "op",
	"connector", "timeout", NULL
};

/*
 * A venture leaf counts records of one `type` matching `filter` (field
 * or field__op to a value, VENTURE's own query parameters) and `q` (an
 * LQL filter), at least `older_than` old, and compares the count with
 * `count` by `op` (gte when absent).  `type: confirmation` counts the
 * staged changes waiting for approval instead; it takes `older_than`
 * and no filter.  `connector` picks one of the agent's venture
 * connectors by name when it has more than one.
 */
static gboolean
valid_venture(
	JsonObject   *fields,
	const gchar  *path,
	GError      **error
){
	g_autoptr(GError) local = NULL;
	const gchar *type;
	const gchar *text;
	gboolean confirmations;
	gboolean set = FALSE;
	gint64 count = 0;

	if (!clawt_condition_leaf_known(fields, path, VENTURE_FIELDS, error))
		return FALSE;

	type = clawt_condition_leaf_need_string(fields, "type", path, error);

	if (type == NULL)
		return FALSE;

	if (!clawt_venture_query_type_is_valid(type)) {
		clawt_condition_leaf_fail(error, path, "type",
		                          "must be a VENTURE record type (ticket, "
		                          "invoice, ...) or confirmation");
		return FALSE;
	}

	confirmations = g_strcmp0(type, CLAWT_VENTURE_QUERY_CONFIRMATIONS) == 0;

	if (json_object_has_member(fields, "filter")) {
		JsonNode *node = json_object_get_member(fields, "filter");
		g_autoptr(GList) keys = NULL;
		GList *link;

		if (confirmations) {
			clawt_condition_leaf_fail(error, path, "filter",
			                          "does not apply to confirmation");
			return FALSE;
		}

		if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node)) {
			clawt_condition_leaf_fail(error, path, "filter",
			                          "must be a mapping of field to value");
			return FALSE;
		}

		keys = json_object_get_members(json_node_get_object(node));

		for (link = keys; link != NULL; link = link->next) {
			JsonNode *value = json_object_get_member(
				json_node_get_object(node), link->data);
			g_autofree gchar *field = g_strdup_printf("filter.%s",
			                                          (gchar *)link->data);

			if (!clawt_venture_query_filter_key_is_valid(link->data)) {
				clawt_condition_leaf_fail(
					error, path, field,
					"is not a field (or field__op); limit, offset, order, "
					"stage and q are not filters");
				return FALSE;
			}

			if (value == NULL || !JSON_NODE_HOLDS_VALUE(value) ||
			    (json_node_get_value_type(value) != G_TYPE_STRING &&
			     json_node_get_value_type(value) != G_TYPE_INT64 &&
			     json_node_get_value_type(value) != G_TYPE_DOUBLE &&
			     json_node_get_value_type(value) != G_TYPE_BOOLEAN)) {
				clawt_condition_leaf_fail(error, path, field,
				                          "must be a string, a number or "
				                          "true/false");
				return FALSE;
			}
		}
	}

	text = clawt_condition_leaf_opt_string(fields, "q", path, &local);

	if (local != NULL) {
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}

	if (text != NULL && confirmations) {
		clawt_condition_leaf_fail(error, path, "q",
		                          "does not apply to confirmation");
		return FALSE;
	}

	if (text != NULL && strlen(text) > VENTURE_Q_MAX) {
		clawt_condition_leaf_fail(error, path, "q", "is longer than 4 KiB");
		return FALSE;
	}

	text = clawt_condition_leaf_opt_string(fields, "older_than", path,
	                                       &local);

	if (local != NULL) {
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}

	if (text != NULL) {
		gint64 seconds = 0;

		if (!clawt_condition_parse_duration(text, &seconds, NULL) ||
		    seconds < 1) {
			clawt_condition_leaf_fail(error, path, "older_than",
			                          "must be a duration (1h, 2d)");
			return FALSE;
		}
	}

	if (!clawt_condition_leaf_opt_int(fields, "count", path, &set, &count,
	                                  error))
		return FALSE;

	if (!set) {
		clawt_condition_leaf_fail(error, path, "count", "is required");
		return FALSE;
	}

	if (count < 0) {
		clawt_condition_leaf_fail(error, path, "count",
		                          "must be 0 or more");
		return FALSE;
	}

	text = clawt_condition_leaf_opt_string(fields, "op", path, &local);

	if (local != NULL) {
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}

	if (text != NULL && (!clawt_condition_leaf_op_is_known(text) ||
	                     g_strcmp0(text, "contains") == 0)) {
		clawt_condition_leaf_fail(error, path, "op",
		                          "must be eq, ne, gt, gte, lt or lte");
		return FALSE;
	}

	clawt_condition_leaf_opt_string(fields, "connector", path, &local);

	if (local != NULL) {
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}

	if (!clawt_condition_leaf_check_timeout(fields, path, error))
		return FALSE;

	if (clawt_condition_leaf_timeout(fields) > VENTURE_TIMEOUT_MAX) {
		clawt_condition_leaf_fail(error, path, "timeout",
		                          "must be at most 120 seconds for venture");
		return FALSE;
	}

	return TRUE;
}

/*
 * Compares @actual with the leaf's `count` by its `op`, gte when absent:
 * the same rule the task leaf counts by.
 */
static gboolean
count_holds(
	JsonObject *fields,
	gint64      actual
){
	g_autoptr(JsonNode) left = json_node_new(JSON_NODE_VALUE);
	g_autoptr(JsonNode) right = json_node_new(JSON_NODE_VALUE);
	const gchar *op = "gte";

	if (json_object_has_member(fields, "op"))
		op = json_object_get_string_member(fields, "op");

	json_node_set_int(left, actual);
	json_node_set_int(right, json_object_get_int_member(fields, "count"));

	return clawt_condition_leaf_compare(left, op, right);
}

/*
 * The daemon reads as the routine agent's own venture connector, the
 * token its venture tools are started with, and answers `count`.  No
 * fleet check: VENTURE's access policy is what decides what that token
 * may count, and it is the agent's own.
 */
static void
eval_venture(
	ClawtConditionContext *ctx,
	JsonObject            *fields,
	const gchar           *path,
	JsonObject            *prior,
	JsonObject            *out_leaf,
	JsonObject            *out_prior
){
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) fact = NULL;
	JsonObject *value;
	gint64 count;

	(void)path;
	(void)prior;
	(void)out_prior;

	fact = clawt_condition_leaf_ask(ctx, "venture", fields, &error);

	if (fact == NULL || !json_object_has_member(fact, "count")) {
		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		                         error != NULL ? error->message
		                                       : "VENTURE was not read",
		                         NULL);
		return;
	}

	count = json_object_get_int_member(fact, "count");
	value = json_object_new();
	json_object_set_int_member(value, "count", count);
	clawt_condition_leaf_set(out_leaf,
	                         count_holds(fields, count)
	                             ? CLAWT_CONDITION_TRUE
	                             : CLAWT_CONDITION_FALSE,
	                         NULL, value);
}

/* ── usage ───────────────────────────────────────────────────────── */

static const gchar *const USAGE_FIELDS[] = {
	"kind", "for", "measure", "provider", "login", "window", "left_below",
	"agent", "usd_above", "project", "spent_above", NULL
};

/* Which fields each measure takes, beside kind, for and measure. */
static const gchar *const USAGE_PLAN_FIELDS[] = {
	"provider", "login", "window", "left_below", NULL
};
static const gchar *const USAGE_COST_FIELDS[] = {
	"agent", "usd_above", NULL
};
static const gchar *const USAGE_PROJECT_FIELDS[] = {
	"project", "spent_above", NULL
};

/* A number field, whole or not; @out is set only when it is one. */
static gboolean
number_field(
	JsonObject  *fields,
	const gchar *key,
	gdouble     *out
){
	JsonNode *node;

	if (!json_object_has_member(fields, key))
		return FALSE;

	node = json_object_get_member(fields, key);

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node))
		return FALSE;

	if (json_node_get_value_type(node) == G_TYPE_INT64) {
		*out = (gdouble)json_node_get_int(node);
		return TRUE;
	}

	if (json_node_get_value_type(node) == G_TYPE_DOUBLE) {
		*out = json_node_get_double(node);
		return TRUE;
	}

	return FALSE;
}

static gboolean
in_list(
	const gchar        *name,
	const gchar *const *list
){
	guint i;

	for (i = 0; list[i] != NULL; i++) {
		if (g_strcmp0(name, list[i]) == 0)
			return TRUE;
	}

	return FALSE;
}

/*
 * A usage leaf is one of three measures:
 *
 *   plan     a provider plan window with less than `left_below` percent
 *            left; `provider`, `login` and `window` (its label) narrow
 *            which windows count
 *   cost     today's spend (local day) above `usd_above` dollars, the
 *            fleet's, or one `agent`'s
 *   project  `project` has spent at least `spent_above` percent of this
 *            month's budget
 *
 * A field of another measure is refused rather than ignored.
 */
static gboolean
valid_usage(
	JsonObject   *fields,
	const gchar  *path,
	GError      **error
){
	g_autoptr(GError) local = NULL;
	g_autoptr(GList) members = NULL;
	const gchar *const *own;
	const gchar *measure;
	const gchar *needed;
	GList *link;
	gdouble number = 0.0;

	if (!clawt_condition_leaf_known(fields, path, USAGE_FIELDS, error))
		return FALSE;

	measure = clawt_condition_leaf_need_string(fields, "measure", path,
	                                           error);

	if (measure == NULL)
		return FALSE;

	if (g_strcmp0(measure, "plan") == 0) {
		own = USAGE_PLAN_FIELDS;
		needed = "left_below";
	} else if (g_strcmp0(measure, "cost") == 0) {
		own = USAGE_COST_FIELDS;
		needed = "usd_above";
	} else if (g_strcmp0(measure, "project") == 0) {
		own = USAGE_PROJECT_FIELDS;
		needed = "spent_above";
	} else {
		clawt_condition_leaf_fail(error, path, "measure",
		                          "must be plan, cost or project");
		return FALSE;
	}

	members = json_object_get_members(fields);

	for (link = members; link != NULL; link = link->next) {
		const gchar *name = link->data;

		if (g_strcmp0(name, "kind") == 0 || g_strcmp0(name, "for") == 0 ||
		    g_strcmp0(name, "measure") == 0 || in_list(name, own))
			continue;

		{
			g_autofree gchar *why = g_strdup_printf(
				"does not apply to measure %s", measure);

			clawt_condition_leaf_fail(error, path, name, why);
		}
		return FALSE;
	}

	if (!number_field(fields, needed, &number)) {
		clawt_condition_leaf_fail(error, path, needed,
		                          "is required, and is a number");
		return FALSE;
	}

	if (number < 0.0 ||
	    (g_strcmp0(needed, "usd_above") != 0 && number > 100.0)) {
		clawt_condition_leaf_fail(error, path, needed,
		                          g_strcmp0(needed, "usd_above") == 0
		                              ? "must be 0 or more"
		                              : "must be a percentage, 0 to 100");
		return FALSE;
	}

	for (link = members; link != NULL; link = link->next) {
		const gchar *name = link->data;

		if (g_strcmp0(name, "provider") != 0 &&
		    g_strcmp0(name, "login") != 0 &&
		    g_strcmp0(name, "window") != 0 &&
		    g_strcmp0(name, "agent") != 0 &&
		    g_strcmp0(name, "project") != 0)
			continue;

		if (clawt_condition_leaf_need_string(fields, name, path,
		                                     &local) == NULL) {
			g_propagate_error(error, g_steal_pointer(&local));
			return FALSE;
		}
	}

	if (g_strcmp0(measure, "project") == 0 &&
	    !json_object_has_member(fields, "project")) {
		clawt_condition_leaf_fail(error, path, "project", "is required");
		return FALSE;
	}

	return TRUE;
}

/* Whether @login and @window are among the ones the leaf names. */
static gboolean
window_selected(
	JsonObject *fields,
	JsonObject *login,
	JsonObject *window
){
	const gchar *wanted;

	if (json_object_has_member(fields, "provider")) {
		wanted = json_object_get_string_member(fields, "provider");

		if (!json_object_has_member(login, "provider") ||
		    g_strcmp0(json_object_get_string_member(login, "provider"),
		              wanted) != 0)
			return FALSE;
	}

	if (json_object_has_member(fields, "login")) {
		wanted = json_object_get_string_member(fields, "login");

		if (!json_object_has_member(login, "id") ||
		    g_strcmp0(json_object_get_string_member(login, "id"),
		              wanted) != 0)
			return FALSE;
	}

	if (json_object_has_member(fields, "window")) {
		wanted = json_object_get_string_member(fields, "window");

		if (!json_object_has_member(window, "label") ||
		    g_ascii_strcasecmp(json_object_get_string_member(window,
		                                                     "label"),
		                       wanted) != 0)
			return FALSE;
	}

	return TRUE;
}

/*
 * plan: TRUE when any selected window has less than `left_below`
 * percent left.  The lowest is reported.  No selected window that says
 * how much is left is ERROR: a provider that has not been read, or that
 * gives no direction, has not said the plan is fine.
 */
static void
judge_plan(
	JsonObject *fields,
	JsonObject *fact,
	JsonObject *out_leaf
){
	JsonArray *logins = NULL;
	JsonObject *value;
	gdouble threshold = 0.0;
	gdouble lowest = 101.0;
	const gchar *lowest_label = NULL;
	const gchar *lowest_login = NULL;
	guint i;

	number_field(fields, "left_below", &threshold);

	if (json_object_has_member(fact, "logins") &&
	    JSON_NODE_HOLDS_ARRAY(json_object_get_member(fact, "logins")))
		logins = json_object_get_array_member(fact, "logins");

	for (i = 0; logins != NULL && i < json_array_get_length(logins); i++) {
		JsonNode *node = json_array_get_element(logins, i);
		JsonObject *login;
		JsonArray *windows;
		guint w;

		if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
			continue;

		login = json_node_get_object(node);

		if (!json_object_has_member(login, "windows") ||
		    !JSON_NODE_HOLDS_ARRAY(json_object_get_member(login,
		                                                  "windows")))
			continue;

		windows = json_object_get_array_member(login, "windows");

		for (w = 0; w < json_array_get_length(windows); w++) {
			JsonNode *wnode = json_array_get_element(windows, w);
			JsonObject *window;
			gdouble left = 0.0;

			if (wnode == NULL || !JSON_NODE_HOLDS_OBJECT(wnode))
				continue;

			window = json_node_get_object(wnode);

			if (!window_selected(fields, login, window) ||
			    !clawt_usage_window_remaining(window, &left))
				continue;

			if (left < lowest) {
				lowest = left;
				lowest_label = json_object_has_member(window, "label")
				               ? json_object_get_string_member(window,
				                                               "label")
				               : NULL;
				lowest_login = json_object_has_member(login, "id")
				               ? json_object_get_string_member(login, "id")
				               : NULL;
			}
		}
	}

	if (lowest > 100.0) {
		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		                         "no provider plan window that matches says "
		                         "how much is left (it may not have been "
		                         "read yet)",
		                         NULL);
		return;
	}

	value = json_object_new();
	json_object_set_double_member(value, "left_percent", lowest);

	if (lowest_label != NULL)
		json_object_set_string_member(value, "window", lowest_label);

	if (lowest_login != NULL)
		json_object_set_string_member(value, "login", lowest_login);

	clawt_condition_leaf_set(out_leaf,
	                         lowest < threshold ? CLAWT_CONDITION_TRUE
	                                            : CLAWT_CONDITION_FALSE,
	                         NULL, value);
}

/*
 * Every usage leaf is a fleet read: plan windows are the fleet's
 * logins, a project's spend is every agent's work on it, and a day's
 * cost -- even one agent's -- is the operator's money.  So the chief of
 * staff and team leads may, and anybody else needs condition.fleet=allow
 * (clawt_condition_context_may_fleet(), the check the other fleet reads
 * use).
 */
static void
eval_usage(
	ClawtConditionContext *ctx,
	JsonObject            *fields,
	const gchar           *path,
	JsonObject            *prior,
	JsonObject            *out_leaf,
	JsonObject            *out_prior
){
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) fact = NULL;
	const gchar *measure = json_object_get_string_member(fields, "measure");
	JsonObject *value;

	(void)path;
	(void)prior;
	(void)out_prior;

	if (!clawt_condition_context_may_fleet(ctx, &error)) {
		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		                         error->message, NULL);
		return;
	}

	fact = clawt_condition_leaf_ask(ctx, "usage", fields, &error);

	if (fact == NULL) {
		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		                         error != NULL ? error->message
		                                       : "usage was not read",
		                         NULL);
		return;
	}

	if (g_strcmp0(measure, "plan") == 0) {
		judge_plan(fields, fact, out_leaf);
		return;
	}

	if (g_strcmp0(measure, "cost") == 0) {
		gdouble above = 0.0;
		gint64 micros;

		if (!json_object_has_member(fact, "micros")) {
			clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
			                         "the day's spend was not read", NULL);
			return;
		}

		number_field(fields, "usd_above", &above);
		micros = json_object_get_int_member(fact, "micros");
		value = json_object_new();
		json_object_set_int_member(value, "micros", micros);
		json_object_set_double_member(value, "usd",
		                              (gdouble)micros / 1000000.0);
		clawt_condition_leaf_set(out_leaf,
		                         (gdouble)micros > above * 1000000.0
		                             ? CLAWT_CONDITION_TRUE
		                             : CLAWT_CONDITION_FALSE,
		                         NULL, value);
		return;
	}

	{
		gdouble spent_above = 0.0;
		gint64 spent;
		gint64 budget;
		gdouble percent;

		if (!json_object_has_member(fact, "spent_micros") ||
		    !json_object_has_member(fact, "budget_micros") ||
		    json_object_get_int_member(fact, "budget_micros") <= 0) {
			clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
			                         "the project has no monthly budget to "
			                         "measure against", NULL);
			return;
		}

		number_field(fields, "spent_above", &spent_above);
		spent = json_object_get_int_member(fact, "spent_micros");
		budget = json_object_get_int_member(fact, "budget_micros");
		percent = 100.0 * (gdouble)spent / (gdouble)budget;
		value = json_object_new();
		json_object_set_int_member(value, "spent_micros", spent);
		json_object_set_int_member(value, "budget_micros", budget);
		json_object_set_double_member(value, "spent_percent", percent);
		clawt_condition_leaf_set(out_leaf,
		                         percent >= spent_above
		                             ? CLAWT_CONDITION_TRUE
		                             : CLAWT_CONDITION_FALSE,
		                         NULL, value);
	}
}

/* ── integration and connector ───────────────────────────────────── */

static const gchar *const INTEGRATION_FIELDS[] = {
	"kind", "for", "integration", "agent", "state", NULL
};

static const gchar *const CONNECTOR_FIELDS[] = {
	"kind", "for", "connector", "agent", "state", "expires_within", NULL
};

/* A string field that must be one of @allowed, when present. */
static gboolean
one_of(
	JsonObject          *fields,
	const gchar         *key,
	const gchar         *path,
	const gchar *const  *allowed,
	const gchar         *say,
	gboolean             required,
	GError             **error
){
	g_autoptr(GError) local = NULL;
	const gchar *text;

	if (!json_object_has_member(fields, key)) {
		if (!required)
			return TRUE;

		clawt_condition_leaf_fail(error, path, key, "is required");
		return FALSE;
	}

	text = clawt_condition_leaf_need_string(fields, key, path, &local);

	if (text == NULL) {
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}

	if (!in_list(text, allowed)) {
		clawt_condition_leaf_fail(error, path, key, say);
		return FALSE;
	}

	return TRUE;
}

/*
 * `integration` names an instance or a binding (or a type, for an
 * agent's own inline block); `state` is active or inactive; `agent`
 * looks at another agent's, which is a fleet read.
 */
static gboolean
valid_integration(
	JsonObject   *fields,
	const gchar  *path,
	GError      **error
){
	static const gchar *const states[] = { "active", "inactive", NULL };
	g_autoptr(GError) local = NULL;

	if (!clawt_condition_leaf_known(fields, path, INTEGRATION_FIELDS, error))
		return FALSE;

	if (clawt_condition_leaf_need_string(fields, "integration", path,
	                                     error) == NULL)
		return FALSE;

	clawt_condition_leaf_opt_string(fields, "agent", path, &local);

	if (local != NULL) {
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}

	return one_of(fields, "state", path, states,
	              "must be active or inactive", TRUE, error);
}

/*
 * `connector` names one of the agent's connectors; `state` is
 * connected, disconnected or expired, and/or `expires_within` is a
 * duration.  At least one of the two.
 */
static gboolean
valid_connector(
	JsonObject   *fields,
	const gchar  *path,
	GError      **error
){
	static const gchar *const states[] = {
		"connected", "disconnected", "expired", NULL
	};
	g_autoptr(GError) local = NULL;
	const gchar *within;

	if (!clawt_condition_leaf_known(fields, path, CONNECTOR_FIELDS, error))
		return FALSE;

	if (clawt_condition_leaf_need_string(fields, "connector", path,
	                                     error) == NULL)
		return FALSE;

	clawt_condition_leaf_opt_string(fields, "agent", path, &local);

	if (local != NULL) {
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}

	if (!one_of(fields, "state", path, states,
	            "must be connected, disconnected or expired", FALSE, error))
		return FALSE;

	within = clawt_condition_leaf_opt_string(fields, "expires_within", path,
	                                         &local);

	if (local != NULL) {
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}

	if (within != NULL) {
		gint64 seconds = 0;

		if (!clawt_condition_parse_duration(within, &seconds, NULL) ||
		    seconds < 1) {
			clawt_condition_leaf_fail(error, path, "expires_within",
			                          "must be a duration (7d, 12h)");
			return FALSE;
		}
	}

	if (!json_object_has_member(fields, "state") && within == NULL) {
		clawt_condition_leaf_fail(error, path, "state",
		                          "give state, expires_within, or both");
		return FALSE;
	}

	return TRUE;
}

/*
 * The fleet gate both leaves share: looking at your own is yours;
 * looking at another agent's goes through the same check every other
 * fleet read does.
 */
static gboolean
own_or_fleet(
	ClawtConditionContext  *ctx,
	JsonObject             *fields,
	JsonObject             *out_leaf
){
	g_autoptr(GError) error = NULL;

	if (clawt_condition_leaf_same_agent(fields, ctx) ||
	    clawt_condition_context_may_fleet(ctx, &error))
		return TRUE;

	clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
	                         error != NULL ? error->message
	                                       : "that is a fleet read",
	                         NULL);
	return FALSE;
}

static gboolean
fact_flag(
	JsonObject  *fact,
	const gchar *key
){
	return json_object_has_member(fact, key) &&
	       json_object_get_boolean_member(fact, key);
}

/*
 * active is the integration reaching the agent and switched on.  A name
 * that is nowhere in the fleet is ERROR, not inactive: a typo must not
 * read as a fact about an integration.
 */
static void
eval_integration(
	ClawtConditionContext *ctx,
	JsonObject            *fields,
	const gchar           *path,
	JsonObject            *prior,
	JsonObject            *out_leaf,
	JsonObject            *out_prior
){
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) fact = NULL;
	const gchar *wanted = json_object_get_string_member(fields, "state");
	JsonObject *value;
	gboolean active;

	(void)path;
	(void)prior;
	(void)out_prior;

	if (!own_or_fleet(ctx, fields, out_leaf))
		return;

	fact = clawt_condition_leaf_ask(ctx, "integration", fields, &error);

	if (fact == NULL) {
		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		                         error != NULL ? error->message
		                                       : "the integration was not "
		                                         "read",
		                         NULL);
		return;
	}

	if (!fact_flag(fact, "exists")) {
		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		                         "there is no integration by that name",
		                         NULL);
		return;
	}

	active = fact_flag(fact, "bound") && fact_flag(fact, "enabled");
	value = json_object_new();
	json_object_set_string_member(value, "state",
	                              active ? "active" : "inactive");
	clawt_condition_leaf_set(out_leaf,
	                         (g_strcmp0(wanted, "active") == 0) == active
	                             ? CLAWT_CONDITION_TRUE
	                             : CLAWT_CONDITION_FALSE,
	                         NULL, value);
}

/*
 * connected is a token the connector can use now; expired is one past
 * its expiry with nothing to renew it; disconnected is no token, or a
 * connector switched off.  expires_within holds for a token that will
 * stop working within the window, or already has: one that renews
 * itself never does (clawt_connector_state() reads it the same way).
 * With both fields, both must hold.
 */
static void
eval_connector(
	ClawtConditionContext *ctx,
	JsonObject            *fields,
	const gchar           *path,
	JsonObject            *prior,
	JsonObject            *out_leaf,
	JsonObject            *out_prior
){
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) fact = NULL;
	JsonObject *value;
	const gchar *state;
	gint64 now = clawt_condition_context_get_now(ctx) / G_USEC_PER_SEC;
	gint64 expires_at = 0;
	gboolean renewable;
	gboolean holds = TRUE;

	(void)path;
	(void)prior;
	(void)out_prior;

	if (!own_or_fleet(ctx, fields, out_leaf))
		return;

	fact = clawt_condition_leaf_ask(ctx, "connector", fields, &error);

	if (fact == NULL) {
		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		                         error != NULL ? error->message
		                                       : "the connector was not read",
		                         NULL);
		return;
	}

	if (!fact_flag(fact, "exists")) {
		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		                         "there is no connector by that name", NULL);
		return;
	}

	if (json_object_has_member(fact, "expires_at"))
		expires_at = json_object_get_int_member(fact, "expires_at");

	renewable = fact_flag(fact, "renewable");

	if (!fact_flag(fact, "bound") || !fact_flag(fact, "enabled") ||
	    !fact_flag(fact, "connected"))
		state = "disconnected";
	else if (clawt_connector_state(TRUE, expires_at, renewable, now) ==
	         CLAWT_CONNECTOR_EXPIRED)
		state = "expired";
	else
		state = "connected";

	if (json_object_has_member(fields, "state"))
		holds = g_strcmp0(json_object_get_string_member(fields, "state"),
		                  state) == 0;

	if (json_object_has_member(fields, "expires_within")) {
		gint64 window = 0;

		clawt_condition_parse_duration(
			json_object_get_string_member(fields, "expires_within"),
			&window, NULL);

		if (g_strcmp0(state, "disconnected") == 0 || expires_at <= 0 ||
		    renewable || expires_at - now > window)
			holds = FALSE;
	}

	value = json_object_new();
	json_object_set_string_member(value, "state", state);
	json_object_set_int_member(value, "expires_at", expires_at);
	json_object_set_boolean_member(value, "renewable", renewable);
	clawt_condition_leaf_set(out_leaf,
	                         holds ? CLAWT_CONDITION_TRUE
	                               : CLAWT_CONDITION_FALSE,
	                         NULL, value);
}

/* ── How many leaves start a process ─────────────────────────────── */

/*
 * command, script_file, git and crispy each start a process on the
 * agent's computer at every check, and crispy a compiler too on a cold
 * cache.  tools.condition_exec_limit bounds how many of them one agent's
 * routines hold.  A git leaf is one of them: rev-parse and tag --list
 * are processes, the same as a command leaf.
 */
gboolean
clawt_condition_kind_starts_process(
	const gchar *kind
){
	return g_strcmp0(kind, "command") == 0 ||
	       g_strcmp0(kind, "script_file") == 0 ||
	       g_strcmp0(kind, "git") == 0 ||
	       g_strcmp0(kind, "crispy") == 0;
}

guint
clawt_condition_count_exec_leaves(
	ClawtCondition *self
){
	guint count = 0;
	guint i;

	if (self == NULL)
		return 0;

	if (self->op == CLAWT_CONDITION_OP_LEAF)
		return clawt_condition_kind_starts_process(self->kind) ? 1 : 0;

	for (i = 0; self->children != NULL && i < self->children->len; i++)
		count += clawt_condition_count_exec_leaves(
			g_ptr_array_index(self->children, i));

	return count;
}

/*
 * The same walk.  A condition wait and a routine.test of an unsaved
 * tree count these: a wait repeats on an interval and a test must not
 * be a way around a budget the saved routines already filled.  Saved
 * routines use clawt_condition_count_exec_leaves(), which counts the
 * same four kinds.
 */
static gboolean
kind_is_process_leaf(
	const gchar *kind
){
	return clawt_condition_kind_starts_process(kind);
}

guint
clawt_condition_count_process_leaves(
	ClawtCondition *self
){
	guint count = 0;
	guint i;

	if (self == NULL)
		return 0;

	if (self->op == CLAWT_CONDITION_OP_LEAF)
		return kind_is_process_leaf(self->kind) ? 1 : 0;

	for (i = 0; self->children != NULL && i < self->children->len; i++)
		count += clawt_condition_count_process_leaves(
			g_ptr_array_index(self->children, i));

	return count;
}

/* ── inbox ────────────────────────────────────────────────────────── */

static const gchar *const INBOX_FIELDS[] = {
	"kind", "for", "inbox", "from", "subject", "within", NULL
};

/*
 * A message in one of the agent's own inboxes: `from` and/or `subject`
 * (text each contains), optionally one `inbox` by label, received in the
 * last `within` (default 1h) -- so mail that beat the wait being set
 * still counts, which for "sign up, then wait for the activation mail"
 * is the ordinary race.
 */
static gboolean
valid_inbox(
	JsonObject   *fields,
	const gchar  *path,
	GError      **error
){
	static const gchar *const texts[] = { "inbox", "from", "subject", "within",
	                                      NULL };
	g_autoptr(GError) local = NULL;
	const gchar *within;
	guint i;

	if (!clawt_condition_leaf_known(fields, path, INBOX_FIELDS, error))
		return FALSE;

	for (i = 0; texts[i] != NULL; i++) {
		clawt_condition_leaf_opt_string(fields, texts[i], path, &local);
		if (local != NULL) {
			g_propagate_error(error, g_steal_pointer(&local));
			return FALSE;
		}
	}

	if (!json_object_has_member(fields, "from") &&
	    !json_object_has_member(fields, "subject")) {
		clawt_condition_leaf_fail(error, path, "from",
		                          "give from, subject, or both -- a wait for "
		                          "any mail at all is what `wake` is for");
		return FALSE;
	}

	within = clawt_condition_leaf_opt_string(fields, "within", path, &local);
	if (within != NULL) {
		gint64 seconds = 0;

		if (!clawt_condition_parse_duration(within, &seconds, NULL) ||
		    seconds < 1) {
			clawt_condition_leaf_fail(error, path, "within",
			                          "must be a duration (30m, 2h)");
			return FALSE;
		}
	}

	return TRUE;
}

/*
 * TRUE once a matching message is in the inbox.  The value names the
 * message, so the notice says which id to read and the daemon can claim
 * it -- when the check wakes somebody, never when it only looks.
 */
static void
eval_inbox(
	ClawtConditionContext *ctx,
	JsonObject            *fields,
	const gchar           *path,
	JsonObject            *prior,
	JsonObject            *out_leaf,
	JsonObject            *out_prior
){
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) fact = NULL;
	JsonObject *value;

	(void)path;
	(void)prior;
	(void)out_prior;

	fact = clawt_condition_leaf_ask(ctx, "inbox", fields, &error);
	if (fact == NULL) {
		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		                         error != NULL ? error->message
		                                       : "the inbox was not read",
		                         NULL);
		return;
	}

	if (!fact_flag(fact, "has_inbox")) {
		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		                         "you have no inbox by that label", NULL);
		return;
	}

	if (!fact_flag(fact, "found")) {
		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_FALSE, NULL, NULL);
		return;
	}

	value = json_object_new();
	json_object_set_string_member(value, "inbox",
	                              json_object_get_string_member(fact, "inbox"));
	json_object_set_string_member(value, "id",
	                              json_object_get_string_member(fact, "id"));
	json_object_set_string_member(value, "from_address",
	                              json_object_get_string_member(fact,
	                                                            "from_address"));
	json_object_set_string_member(value, "subject",
	                              json_object_get_string_member(fact, "subject"));
	clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_TRUE, NULL, value);
}

/* ── Registration ────────────────────────────────────────────────── */

void
clawt_condition_register_service_leaves(void)
{
	static const ClawtLeafOps rows[] = {
		{ "crispy", TRUE, valid_crispy, eval_crispy },
		{ "venture", TRUE, valid_venture, eval_venture },
		{ "usage", TRUE, valid_usage, eval_usage },
		{ "integration", TRUE, valid_integration, eval_integration },
		{ "connector", TRUE, valid_connector, eval_connector },
		{ "inbox", TRUE, valid_inbox, eval_inbox }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(rows); i++)
		clawt_condition_register_leaf(&rows[i]);
}
