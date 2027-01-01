/*
 * clawt-sandbox.c - Deciding what a host command may touch
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "computer/clawt-sandbox.h"
#include "computer/clawt-computer-files-private.h"
#include "computer/clawt-sandbox-private.h"

#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>

struct _ClawtSandbox {
    GObject parent_instance;

    ClawtConfineMode  mode;
    gchar            *root;
    GPtrArray        *allow_paths;
    GPtrArray        *mount_paths;
    GArray           *mount_writable;   /* gboolean, parallel to mount_paths */
    GPtrArray        *deny_paths;
    gboolean          allow_network;
    gboolean          allow_sudo;
    gboolean          remote;

    /*
     * Set only for a confined agent's own process: an empty tmpfs over
     * this path, so the AI CLI has a $HOME to write dotfiles in that is
     * not the operator's.  NULL leaves the home directory absent, which
     * is what a clawtilla_computer_exec box has always had.
     */
    gchar            *private_home;
    gboolean          agent_confined;
    /* Inverted so that a new sandbox offers the tool. */
    gboolean          exec_withheld;

    /* Symlinks to recreate inside: pairs of (link path, target). */
    GPtrArray        *symlinks;

    /*
     * Binds of one path at another (bwrap only): parallel arrays, the
     * host source, where it appears inside, and whether it is writable.
     * A rehearsal copy's private login is bound where the CLI looks for
     * its login (security review of VENTURE #148).
     */
    GPtrArray        *bind_sources;
    GPtrArray        *bind_dests;
    GArray           *bind_writable;

    /*
     * ClawtSandboxMutation flags, always 0 outside
     * tests/test-sandbox-probe.c: see clawt-sandbox-private.h.
     */
    guint             mutations;

    /*
     * A deferred sandbox (clawt_sandbox_new_deferred()) holds its paths
     * as given until clawt_sandbox_resolve(): set until then, read with
     * g_atomic_int_get() so a reader that finds it clear takes no lock.
     * @resolve_lock serialises the resolve with an add arriving while it
     * is still pending.
     */
    gint              pending;
    GMutex            resolve_lock;

    /*
     * Decided by clawt_sandbox_wrap_argv(), in the parent, and read by
     * clawt_sandbox_enter() in the child: whether to put the child in a
     * Landlock domain scoped against abstract unix sockets.
     */
    gboolean          scope_abstract;

    /*
     * The same, for the system call filter: whether bwrap was told to
     * read one from SANDBOX_FILTER_FD, which the child then has to put
     * there.
     */
    gboolean          filter_calls;
};

G_DEFINE_FINAL_TYPE(ClawtSandbox, clawt_sandbox, G_TYPE_OBJECT)

/*
 * One spelling of "put this path in the form we compare in".
 *
 * Every stored path and every candidate goes through here, so the two
 * can never be normalised by different rules -- which is the whole way a
 * containment test comes to be more permissive than it reads.
 *
 * On this machine that is realpath(), which collapses symlinks and ".."
 * together.  On another machine there is nothing to call realpath()
 * against, and clawt_canonicalize_missing() would hand back the string
 * unchanged with its ".." intact; see clawt_sandbox_new_remote().
 */
static gchar *
sandbox_normalize(ClawtSandbox *self, const gchar *path)
{
    /*
     * A relative path here is relative to the root, as it is over there:
     * a command runs with the root as its working directory (VENTURE
     * #751).  Resolved against the daemon's own cwd -- the operator's home
     * under systemd --user -- a relative argument was judged as a path
     * the command would never open, in either direction.  The root
     * itself is never joined to itself.
     */
    if (!self->remote) {
        if (path != NULL && path != self->root && path[0] != '/' &&
            path[0] != '~' && self->root != NULL) {
            g_autofree gchar *joined = g_build_filename(self->root, path,
                                                        NULL);

            return clawt_canonicalize_missing(joined);
        }

        return clawt_canonicalize_missing(path);
    }

    /*
     * A relative path is relative to the remote working directory, which
     * is the root.  Resolved here rather than left alone, or "../etc" is
     * compared against an absolute root, matches nothing, and is refused
     * for the wrong reason -- and "notes" is refused although it is
     * exactly where the agent was told to work.
     */
    if (path != NULL && path[0] != '/' && path[0] != '~' &&
        self->root != NULL) {
        g_autofree gchar *joined = g_build_filename(self->root, path, NULL);

        return clawt_normalize_path_lexically(joined);
    }

    /*
     * "~" is the remote account's home and this process has no way to
     * know it.  Left as written, so it falls outside every allowed root
     * and is refused -- the safe direction, and clawt_sandbox_describe()
     * tells the agent to use absolute paths.
     */
    return clawt_normalize_path_lexically(path);
}

/* Every stored path of a deferred sandbox, normalised in place. */
static void
normalize_all(ClawtSandbox *self, GPtrArray *paths)
{
    guint i;

    for (i = 0; i < paths->len; i++) {
        gchar *raw = g_ptr_array_index(paths, i);

        paths->pdata[i] = sandbox_normalize(self, raw);
        g_free(raw);
    }
}

/*
 * The paths a deferred sandbox was given, resolved by whichever thread
 * gets here first.  The daemon resolves an agent's sandbox on a worker
 * before anything reads it (clawt_daemon's start probes); this is the
 * backstop that keeps every reader correct if something reads one first
 * -- a sandbox that compared candidates resolved by realpath() against
 * stored paths that were not would let a symlinked deny entry lose.
 */
static void
ensure_resolved(ClawtSandbox *self)
{
    if (!g_atomic_int_get(&self->pending))
        return;

    g_mutex_lock(&self->resolve_lock);
    if (g_atomic_int_get(&self->pending)) {
        gchar *root = self->root;

        self->root = sandbox_normalize(self, root);
        g_free(root);
        normalize_all(self, self->allow_paths);
        normalize_all(self, self->mount_paths);
        normalize_all(self, self->deny_paths);
        normalize_all(self, self->bind_sources);
        g_atomic_int_set(&self->pending, 0);
    }
    g_mutex_unlock(&self->resolve_lock);
}

/*
 * Stores @path in @into: normalised now, or as given while the sandbox is
 * deferred, for ensure_resolved() to normalise with the rest.
 */
static void
store_path(ClawtSandbox *self, GPtrArray *into, const gchar *path)
{
    if (g_atomic_int_get(&self->pending)) {
        g_mutex_lock(&self->resolve_lock);
        if (g_atomic_int_get(&self->pending)) {
            g_ptr_array_add(into, g_strdup(path));
            g_mutex_unlock(&self->resolve_lock);
            return;
        }
        g_mutex_unlock(&self->resolve_lock);
    }

    g_ptr_array_add(into, sandbox_normalize(self, path));
}

/*
 * Programs that hand an agent another user's authority.
 *
 * Matched on the basename, so /usr/bin/sudo and a bare sudo are both
 * caught, and checked inside shell one-liners too -- refusing `sudo id`
 * while allowing `sh -c 'sudo id'` would be security theatre.
 */
static const gchar *const escalation_commands[] = {
    "sudo", "pkexec", "doas", "run0", "machinectl", "su", "setpriv",
    NULL
};

/* Shells, whose -c argument is another command that needs the same checks. */
static const gchar *const shell_commands[] = {
    "sh", "bash", "dash", "zsh", "ksh", "fish", "csh", "tcsh",
    NULL
};

static gboolean
basename_matches(const gchar *path, const gchar *const *names)
{
    g_autofree gchar *base = g_path_get_basename(path);
    gsize i;

    for (i = 0; names[i] != NULL; i++) {
        if (g_strcmp0(base, names[i]) == 0)
            return TRUE;
    }

    return FALSE;
}

ClawtSandbox *
clawt_sandbox_new(ClawtConfineMode mode, const gchar *root)
{
    ClawtSandbox *self = g_object_new(CLAWT_TYPE_SANDBOX, NULL);

    self->mode = mode;
    self->root = sandbox_normalize(self, root);

    return self;
}

ClawtSandbox *
clawt_sandbox_new_deferred(ClawtConfineMode mode, const gchar *root)
{
    ClawtSandbox *self = g_object_new(CLAWT_TYPE_SANDBOX, NULL);

    /*
     * The root kept as given: normalising it is realpath(), which on a
     * path under a hung network mount does not return, and this is built
     * on the daemon's main context when an agent's computer is.
     */
    self->mode = mode;
    self->root = g_strdup(root);
    g_atomic_int_set(&self->pending, 1);

    return self;
}

void
clawt_sandbox_resolve(ClawtSandbox *self)
{
    g_return_if_fail(CLAWT_IS_SANDBOX(self));

    ensure_resolved(self);
}

gboolean
clawt_sandbox_is_resolved(ClawtSandbox *self)
{
    g_return_val_if_fail(CLAWT_IS_SANDBOX(self), FALSE);

    return !g_atomic_int_get(&self->pending);
}

ClawtSandbox *
clawt_sandbox_new_remote(ClawtConfineMode mode, const gchar *root)
{
    ClawtSandbox *self = g_object_new(CLAWT_TYPE_SANDBOX, NULL);

    /*
     * Set before the root is stored, which is why this is a constructor
     * and not a setter: the root is normalised on the way in, and a
     * sandbox told afterwards that it is remote would already be holding
     * a path resolved against the wrong machine.
     */
    self->remote = TRUE;
    self->mode = mode;
    self->root = sandbox_normalize(self, root);

    return self;
}

gboolean
clawt_sandbox_is_remote(ClawtSandbox *self)
{
    g_return_val_if_fail(CLAWT_IS_SANDBOX(self), FALSE);

    return self->remote;
}

void
clawt_sandbox_add_mount_path(ClawtSandbox *self, const gchar *path,
                             gboolean writable)
{
    g_return_if_fail(CLAWT_IS_SANDBOX(self));

    if (path == NULL)
        return;

    /*
     * One entry per path (VENTURE #829): the host backend adds its mounts
     * at every start, and each start used to append them again, so a
     * long-lived computer's box carried every mount once per start.  A
     * second add of the same path takes the newer mode.
     */
    {
        g_autofree gchar *normal = g_atomic_int_get(&self->pending)
            ? g_strdup(path) : sandbox_normalize(self, path);
        guint i;

        for (i = 0; i < self->mount_paths->len; i++) {
            if (g_strcmp0(g_ptr_array_index(self->mount_paths, i),
                          normal) != 0)
                continue;

            if (i < self->mount_writable->len)
                g_array_index(self->mount_writable, gboolean, i) = writable;

            return;
        }
    }

    store_path(self, self->mount_paths, path);
    g_array_append_val(self->mount_writable, writable);
}

void
clawt_sandbox_add_bind(ClawtSandbox *self,
                       const gchar  *source,
                       const gchar  *dest,
                       gboolean      writable)
{
    g_return_if_fail(CLAWT_IS_SANDBOX(self));
    g_return_if_fail(source != NULL && dest != NULL);

    /*
     * The source is the daemon's own path, normalised like every other;
     * the destination is kept as written, because it is where a program
     * inside looks -- $HOME/.claude, not wherever a symlink on the host
     * points it.
     */
    store_path(self, self->bind_sources, source);
    g_ptr_array_add(self->bind_dests, g_strdup(dest));
    g_array_append_val(self->bind_writable, writable);
}

void
clawt_sandbox_remove_mount_path(ClawtSandbox *self, const gchar *path)
{
    g_autofree gchar *normal = NULL;
    guint i;

    g_return_if_fail(CLAWT_IS_SANDBOX(self));

    if (path == NULL)
        return;

    ensure_resolved(self);

    /* Backwards, so a removal does not skip the entry after it. */
    normal = sandbox_normalize(self, path);
    for (i = self->mount_paths->len; i > 0; i--) {
        if (g_strcmp0(g_ptr_array_index(self->mount_paths, i - 1),
                      normal) != 0)
            continue;
        g_ptr_array_remove_index(self->mount_paths, i - 1);
        if (i - 1 < self->mount_writable->len)
            g_array_remove_index(self->mount_writable, i - 1);
    }
}

/*
 * Every stored path is canonicalised, because the candidate always is.
 *
 * Comparing a realpath()-resolved candidate against an unresolved stored
 * path means a deny entry that is itself a symlink -- ~/.ssh in a
 * stow-managed home, say -- never matches its own real target, while the
 * broader allow entry still does.  The deny then silently loses.
 */
void
clawt_sandbox_add_allow_path(ClawtSandbox *self, const gchar *path)
{
    g_return_if_fail(CLAWT_IS_SANDBOX(self));
    g_return_if_fail(path != NULL);

    store_path(self, self->allow_paths, path);
}

void
clawt_sandbox_add_deny_path(ClawtSandbox *self, const gchar *path)
{
    g_return_if_fail(CLAWT_IS_SANDBOX(self));
    g_return_if_fail(path != NULL);

    store_path(self, self->deny_paths, path);
}

void
clawt_sandbox_add_symlink(ClawtSandbox *self, const gchar *path)
{
    g_autofree gchar *target = NULL;
    g_autofree gchar *parent = NULL;
    g_autofree gchar *real_parent = NULL;
    g_autofree gchar *name = NULL;
    guint i;

    g_return_if_fail(CLAWT_IS_SANDBOX(self));

    if (path == NULL || !g_file_test(path, G_FILE_TEST_IS_SYMLINK))
        return;

    ensure_resolved(self);
    target = sandbox_normalize(self, path);

    /*
     * The link's directory canonicalised, its own name not: that is the
     * spelling a PATH lookup inside the box will try.
     */
    parent = g_path_get_dirname(path);
    real_parent = sandbox_normalize(self, parent);
    name = g_path_get_basename(path);

    for (i = 0; i < self->symlinks->len; i += 2) {
        g_autofree gchar *candidate =
            g_build_filename(real_parent, name, NULL);

        if (g_strcmp0(g_ptr_array_index(self->symlinks, i), candidate) == 0)
            return;
    }

    g_ptr_array_add(self->symlinks, g_build_filename(real_parent, name,
                                                     NULL));
    g_ptr_array_add(self->symlinks, g_steal_pointer(&target));
}

void
clawt_sandbox_set_allow_network(ClawtSandbox *self, gboolean allow)
{
    g_return_if_fail(CLAWT_IS_SANDBOX(self));
    self->allow_network = allow;
}

void
clawt_sandbox_set_allow_sudo(ClawtSandbox *self, gboolean allow)
{
    g_return_if_fail(CLAWT_IS_SANDBOX(self));
    self->allow_sudo = allow;
}

ClawtConfineMode
clawt_sandbox_get_mode(ClawtSandbox *self)
{
    g_return_val_if_fail(CLAWT_IS_SANDBOX(self), CLAWT_CONFINE_WORKSPACE);
    return self->mode;
}

void
clawt_sandbox_set_private_home(ClawtSandbox *self, const gchar *home)
{
    g_return_if_fail(CLAWT_IS_SANDBOX(self));

    g_clear_pointer(&self->private_home, g_free);

    /*
     * Normalised like every other stored path, so the ordering checks in
     * the builder compare like with like: a home reached through
     * /home -> /var/home would otherwise never be "within" itself.
     */
    if (home != NULL && *home != '\0')
        self->private_home = sandbox_normalize(self, home);
}

void
clawt_sandbox_set_agent_confined(ClawtSandbox *self, gboolean confined)
{
    g_return_if_fail(CLAWT_IS_SANDBOX(self));

    self->agent_confined = confined;
}

void
clawt_sandbox_set_exec_offered(ClawtSandbox *self, gboolean offered)
{
    g_return_if_fail(CLAWT_IS_SANDBOX(self));

    self->exec_withheld = !offered;
}

gboolean
clawt_sandbox_get_exec_offered(ClawtSandbox *self)
{
    g_return_val_if_fail(CLAWT_IS_SANDBOX(self), FALSE);

    return !self->exec_withheld;
}

void
clawt_sandbox_test_set_mutations(
    ClawtSandbox *self,
    guint         mutations
){
    g_return_if_fail(CLAWT_IS_SANDBOX(self));

    self->mutations = mutations;
}

/*
 * Landlock, spelled out here rather than taken from <linux/landlock.h>:
 * the `scoped` member and its flags arrived in Linux 6.12 headers, and a
 * build host with older ones is still a build host.  The syscall numbers
 * are the same on every architecture that has them.
 */
#define SANDBOX_LANDLOCK_CREATE_RULESET_VERSION (1U << 0)
#define SANDBOX_LANDLOCK_SCOPE_ABSTRACT_UNIX    (1ULL << 0)
#define SANDBOX_LANDLOCK_SCOPED_ABI             (6)

typedef struct {
    guint64 handled_access_fs;
    guint64 handled_access_net;
    guint64 scoped;
} SandboxLandlockAttr;

/*
 * The system calls a box does without.
 *
 * Its files, processes and sockets are bubblewrap's; the kernel's key
 * store is nobody's.  It belongs to the user, the box runs as the user,
 * and no namespace divides it, so what the operator keeps there -- a token
 * put in a keyring so that no file has it -- was the box's as well.  The
 * three calls that reach it are gone.  So is a kernel crypto socket, which
 * can be told to use a key by its number, and io_uring, which makes a
 * socket without calling socket().
 *
 * Every way of making a call is covered, or none is: an x86-64 program can
 * make 32-bit calls, which have numbers of their own, and x32 ones, which
 * are refused whole.  socketcall() is the old 32-bit door to socket(), and
 * its arguments are in memory where a filter cannot look, so making any
 * socket through it is refused; a 32-bit program built for a kernel older
 * than 4.3 therefore has no network in a box.
 *
 * Refusals read like a kernel built without the thing, which programs
 * already cope with.
 */
#if defined(__x86_64__)
#define SANDBOX_ARCH_NATIVE  AUDIT_ARCH_X86_64
#define SANDBOX_ARCH_COMPAT  AUDIT_ARCH_I386
#define SANDBOX_COMPAT_ADD_KEY     (286)
#define SANDBOX_COMPAT_REQUEST_KEY (287)
#define SANDBOX_COMPAT_KEYCTL      (288)
#define SANDBOX_COMPAT_SOCKET      (359)
#elif defined(__aarch64__) && defined(__AARCH64EL__)
#define SANDBOX_ARCH_NATIVE  AUDIT_ARCH_AARCH64
#define SANDBOX_ARCH_COMPAT  AUDIT_ARCH_ARM
#define SANDBOX_COMPAT_ADD_KEY     (309)
#define SANDBOX_COMPAT_REQUEST_KEY (310)
#define SANDBOX_COMPAT_KEYCTL      (311)
#define SANDBOX_COMPAT_SOCKET      (281)
#endif

/* Where the child leaves the filter for bwrap; well above what GLib uses. */
#define SANDBOX_FILTER_FD (198)

#if defined(SANDBOX_ARCH_NATIVE) && defined(SYS_memfd_create)
#define SANDBOX_HAS_FILTER (1)

/* The same in every architecture's table, 32-bit ones included. */
#define SANDBOX_NR_IO_URING_SETUP    (425)
#define SANDBOX_NR_IO_URING_REGISTER (427)

#define FILTER_LOAD(member) \
    BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, member))
#define FILTER_ANSWER(err) \
    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | ((err) & SECCOMP_RET_DATA))
#define FILTER_REFUSE(nr) \
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (nr), 0, 1), \
    FILTER_ANSWER(ENOSYS)

/* Call @nr with @value as its first argument (an int: the low word). */
#define FILTER_REFUSE_WITH(nr, value) \
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (nr), 0, 4), \
    FILTER_LOAD(args[0]), \
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (value), 0, 1), \
    FILTER_ANSWER(EAFNOSUPPORT), \
    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)

#define FILTER_REFUSE_IO_URING \
    BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, SANDBOX_NR_IO_URING_SETUP, 0, 2), \
    BPF_JUMP(BPF_JMP | BPF_JGT | BPF_K, SANDBOX_NR_IO_URING_REGISTER, 1, 0), \
    FILTER_ANSWER(ENOSYS)

static const struct sock_filter filter_native[] = {
    FILTER_LOAD(nr),
#if defined(__x86_64__)
    /* x32: the same architecture to the kernel, other numbers. */
    BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000, 0, 1),
    FILTER_ANSWER(ENOSYS),
#endif
    FILTER_REFUSE(__NR_add_key),
    FILTER_REFUSE(__NR_request_key),
    FILTER_REFUSE(__NR_keyctl),
    FILTER_REFUSE_IO_URING,
    FILTER_REFUSE_WITH(__NR_socket, AF_ALG),
    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)
};

/* Entered with the architecture still loaded; any third one has no calls. */
static const struct sock_filter filter_compat[] = {
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SANDBOX_ARCH_COMPAT, 1, 0),
    FILTER_ANSWER(ENOSYS),
    FILTER_LOAD(nr),
    FILTER_REFUSE(SANDBOX_COMPAT_ADD_KEY),
    FILTER_REFUSE(SANDBOX_COMPAT_REQUEST_KEY),
    FILTER_REFUSE(SANDBOX_COMPAT_KEYCTL),
    FILTER_REFUSE_IO_URING,
#if defined(__x86_64__)
    /* socketcall(SYS_SOCKET, ...) */
    FILTER_REFUSE_WITH(102, 1),
#endif
    FILTER_REFUSE_WITH(SANDBOX_COMPAT_SOCKET, AF_ALG),
    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)
};

static const struct sock_filter filter_start[] = {
    FILTER_LOAD(arch),
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SANDBOX_ARCH_NATIVE, 0,
             G_N_ELEMENTS(filter_native))
};

/*
 * Leaves the filter where bwrap was told to read it.  In the child, so
 * async-signal-safe, and with nothing to report a failure to -- nor any
 * need: bwrap reads a descriptor that is not there, says so and ends, and
 * the command is not run without it.
 */
static void
sandbox_leave_filter(void)
{
    static const struct {
        const struct sock_filter *part;
        gsize                     size;
    } parts[] = {
        { filter_start, sizeof(filter_start) },
        { filter_native, sizeof(filter_native) },
        { filter_compat, sizeof(filter_compat) }
    };
    gint fd = (gint)syscall(SYS_memfd_create, "clawt-box-filter", 0);
    gsize i;

    if (fd < 0)
        return;

    for (i = 0; i < G_N_ELEMENTS(parts); i++) {
        if (write(fd, parts[i].part, parts[i].size) !=
            (gssize)parts[i].size) {
            close(fd);
            return;
        }
    }

    if (lseek(fd, 0, SEEK_SET) != 0) {
        close(fd);
        return;
    }

    if (fd != SANDBOX_FILTER_FD) {
        (void)dup2(fd, SANDBOX_FILTER_FD);
        close(fd);
    }
}
#endif

/* Whether this kernel and this build can filter a box's system calls. */
static gboolean
sandbox_can_filter(void)
{
#if defined(SANDBOX_HAS_FILTER)
    return prctl(PR_GET_SECCOMP, 0, 0, 0, 0) >= 0;
#else
    return FALSE;
#endif
}

gboolean
clawt_sandbox_can_scope_abstract_sockets(void)
{
#if defined(SYS_landlock_create_ruleset)
    static gint abi = -2;

    if (abi == -2)
        abi = (gint)syscall(SYS_landlock_create_ruleset, NULL, (gsize)0,
                            SANDBOX_LANDLOCK_CREATE_RULESET_VERSION);

    return abi >= SANDBOX_LANDLOCK_SCOPED_ABI;
#else
    return FALSE;
#endif
}

void
clawt_sandbox_enter(ClawtSandbox *self)
{
#if defined(SYS_landlock_create_ruleset) && defined(SYS_landlock_restrict_self)
    SandboxLandlockAttr attr;
    long ruleset;
#endif

#if defined(SANDBOX_HAS_FILTER)
    if (self != NULL && self->filter_calls)
        sandbox_leave_filter();
#endif

#if defined(SYS_landlock_create_ruleset) && defined(SYS_landlock_restrict_self)
    /*
     * Between fork and exec: only async-signal-safe calls, no GLib, no
     * allocation, and nothing to report a failure to.  A failure leaves
     * the abstract namespace open, which is what this kernel gave us
     * anyway -- clawt_sandbox_wrap_argv() said so in the parent.
     */
    if (self == NULL || !self->scope_abstract)
        return;

    attr.handled_access_fs = 0;
    attr.handled_access_net = 0;
    attr.scoped = SANDBOX_LANDLOCK_SCOPE_ABSTRACT_UNIX;

    ruleset = syscall(SYS_landlock_create_ruleset, &attr, sizeof(attr), 0);

    if (ruleset < 0)
        return;

    /*
     * no_new_privs is what lets an unprivileged process restrict itself.
     * bwrap sets it too, and wrap_argv() only asks for this when the
     * bwrap that will run is not setuid -- a setuid bwrap under
     * no_new_privs could not make its namespaces at all.
     */
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0)
        (void)syscall(SYS_landlock_restrict_self, (int)ruleset, 0);

    close((int)ruleset);
#else
    (void)self;
#endif
}

/* Whether the test hook has taken @which out of this box. */
static gboolean
mutated(ClawtSandbox *self, ClawtSandboxMutation which)
{
    return (self->mutations & (guint)which) != 0;
}

/* CLAWT_SANDBOX_LINK_WALK_LIMIT, under the name the code has always used. */
#define LINK_WALK_LIMIT CLAWT_SANDBOX_LINK_WALK_LIMIT

/*
 * Whether @path is root's by construction: /usr and /etc are bound from
 * the system, and fs.protected_hardlinks stops an unprivileged agent
 * giving their files another name.  Skipping them is what keeps the
 * check from refusing every sandbox on a distribution that hardlinks its
 * own binaries.
 */
static gboolean
link_check_exempt(const gchar *path)
{
    return clawt_path_is_within(path, "/usr") ||
           clawt_path_is_within(path, "/etc");
}

static gboolean
refuse_linked_file(const gchar *path, const gchar *why, GError **error)
{
    struct stat st;

    if (link_check_exempt(path) || stat(path, &st) != 0 ||
        !S_ISREG(st.st_mode) || st.st_nlink <= 1)
        return TRUE;

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                "%s has %u hard links, so %s: another name for the same "
                "file reaches it around the bind. Find them with `find / "
                "-xdev -samefile %s` and remove the others, or copy the "
                "file so it has one name",
                path, (guint)st.st_nlink, why, path);

    return FALSE;
}

/*
 * Walks a denied directory for files with a second name.
 *
 * Covering the directory with a tmpfs removes its names from the box;
 * an inode with another name somewhere the box does bind is still
 * reachable through that one.  Symlinks are not followed: a symlink
 * inside a denied directory names something by path, and paths are what
 * the binds already decide.
 */
static gboolean
refuse_linked_tree(const gchar *root, guint *budget, GError **error)
{
    g_autoptr(GDir) dir = NULL;
    const gchar *name;

    dir = g_dir_open(root, 0, NULL);

    if (dir == NULL)
        return TRUE;

    while ((name = g_dir_read_name(dir)) != NULL) {
        g_autofree gchar *child = g_build_filename(root, name, NULL);
        struct stat st;

        if (*budget == 0) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                        "the denied directory %s holds more than %d "
                        "entries, too many to check for hard links; deny "
                        "something narrower", root, LINK_WALK_LIMIT);
            return FALSE;
        }

        (*budget)--;

        if (lstat(child, &st) != 0)
            continue;

        if (S_ISDIR(st.st_mode)) {
            if (!refuse_linked_tree(child, budget, error))
                return FALSE;
            continue;
        }

        if (S_ISREG(st.st_mode) &&
            !refuse_linked_file(child, "denying its directory does not "
                                "hide it", error))
            return FALSE;
    }

    return TRUE;
}

static GPtrArray *sandbox_denied_places(ClawtSandbox *self,
                                        const gchar  *path);

gboolean
clawt_sandbox_check_links(ClawtSandbox *self, GError **error)
{
    guint i;

    g_return_val_if_fail(CLAWT_IS_SANDBOX(self), FALSE);

    ensure_resolved(self);

    if (self->mode != CLAWT_CONFINE_BWRAP)
        return TRUE;

    if (mutated(self, CLAWT_SANDBOX_MUTATE_SKIP_LINK_CHECK))
        return TRUE;

    /*
     * Read-only binds of a single file.  A directory bound read-only is
     * not walked: it is a CLI's install or a mount somebody declared,
     * often large, and the threat is a second name under a *writable*
     * bind -- which for a directory means the operator bound one inside
     * the other, a decision the mount list already shows.
     */
    for (i = 0; i < self->mount_paths->len; i++) {
        const gchar *path = g_ptr_array_index(self->mount_paths, i);
        gboolean writable = (i < self->mount_writable->len)
            ? g_array_index(self->mount_writable, gboolean, i) : FALSE;

        if (writable)
            continue;

        if (!refuse_linked_file(path, "binding it read-only does not "
                                "stop it being written", error))
            return FALSE;
    }

    /*
     * Denials, the ones the builder emits an operation for.  A denial of
     * something no bind brings in has nothing to leak through.
     */
    for (i = 0; i < self->deny_paths->len; i++) {
        const gchar *path = g_ptr_array_index(self->deny_paths, i);
        g_autoptr(GPtrArray) places = sandbox_denied_places(self, path);
        guint budget = LINK_WALK_LIMIT;

        if (places->len == 0)
            continue;

        if (g_file_test(path, G_FILE_TEST_IS_DIR)) {
            if (!refuse_linked_tree(path, &budget, error))
                return FALSE;
            continue;
        }

        if (!refuse_linked_file(path, "covering it with /dev/null does "
                                "not hide it", error))
            return FALSE;
    }

    return TRUE;
}

gboolean
clawt_sandbox_environment_is_owned(const gchar *name)
{
    if (name == NULL)
        return FALSE;

    return g_strcmp0(name, "TMPDIR") == 0 ||
           g_strcmp0(name, "HOME") == 0 ||
           g_str_has_prefix(name, "XDG_");
}

/*
 * The runtime directory a sandbox gives its occupant: the daemon's own
 * spelling, so a socket path written into the agent's config means the
 * same thing inside and out.  The directory itself is never bound in --
 * it holds the daemon's sockets and every agent's -- so with a private
 * home the builder makes an empty one there and binds back only the
 * sockets this agent needs.
 */
static const gchar *
sandbox_runtime_dir(void)
{
    return g_get_user_runtime_dir();
}

GStrv
clawt_sandbox_wrap_environment(ClawtSandbox        *self,
                               const gchar * const *environment)
{
    g_autoptr(GPtrArray) out = g_ptr_array_new_with_free_func(g_free);
    const gchar *home;
    gsize i;

    g_return_val_if_fail(CLAWT_IS_SANDBOX(self), NULL);

    for (i = 0; environment != NULL && environment[i] != NULL; i++) {
        const gchar *entry = environment[i];
        const gchar *equals = strchr(entry, '=');
        g_autofree gchar *name = (equals != NULL)
            ? g_strndup(entry, (gsize)(equals - entry)) : g_strdup(entry);

        /*
         * Dropped, not overridden later: getenv() returns the first
         * match, so appending the sandbox's value after the agent's
         * would leave the agent's in charge.  That ordering is exactly
         * how an agent's env: used to beat the allowlist.
         */
        if (self->mode == CLAWT_CONFINE_BWRAP &&
            clawt_sandbox_environment_is_owned(name) &&
            !mutated(self, CLAWT_SANDBOX_MUTATE_AGENT_ENV_WINS))
            continue;

        g_ptr_array_add(out, g_strdup(entry));
    }

    if (self->mode == CLAWT_CONFINE_BWRAP) {
        const gchar *runtime = sandbox_runtime_dir();

        home = (self->private_home != NULL) ? self->private_home
                                            : g_get_home_dir();

        /*
         * The box's own /tmp, a tmpfs nothing else can see.  An agent
         * that could set this could aim every temporary file at a host
         * directory the box binds writable -- the exchange, a mount --
         * and have them outlive the box and reach other agents.
         */
        g_ptr_array_add(out, g_strdup("TMPDIR=/tmp"));
        g_ptr_array_add(out, g_strdup_printf("HOME=%s", home));

        /*
         * The daemon's own base directories, never the agent's.  Under a
         * private home they are inside the tmpfs and so empty and
         * private; the CLI's login directory is bound back over its own
         * spelling by whoever built the sandbox.
         */
        g_ptr_array_add(out, g_strdup_printf("XDG_CONFIG_HOME=%s",
                                             g_get_user_config_dir()));
        g_ptr_array_add(out, g_strdup_printf("XDG_DATA_HOME=%s",
                                             g_get_user_data_dir()));
        g_ptr_array_add(out, g_strdup_printf("XDG_CACHE_HOME=%s",
                                             g_get_user_cache_dir()));
        g_ptr_array_add(out, g_strdup_printf("XDG_STATE_HOME=%s",
                                             g_get_user_state_dir()));
        g_ptr_array_add(out, g_strdup_printf("XDG_RUNTIME_DIR=%s",
                                             runtime));
    }

    g_ptr_array_add(out, NULL);

    return (GStrv)g_ptr_array_free(g_steal_pointer(&out), FALSE);
}

gboolean
clawt_sandbox_is_available(ClawtSandbox *self, GError **error)
{
    g_autofree gchar *bwrap = NULL;

    g_return_val_if_fail(CLAWT_IS_SANDBOX(self), FALSE);

    if (self->mode != CLAWT_CONFINE_BWRAP)
        return TRUE;

    bwrap = g_find_program_in_path("bwrap");

    /*
     * Missing bwrap is an error, not a downgrade.  Quietly falling back to
     * a weaker mode would leave an agent the user believes is sandboxed
     * running unsandboxed, which is the worst outcome available.
     */
    if (bwrap == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                            "confine: bwrap needs bubblewrap, which is not "
                            "installed; install it (Fedora: bubblewrap) or "
                            "choose another confinement mode");
        return FALSE;
    }

    /* Said here; bwrap would refuse each command later on its own. */
    if (!sandbox_can_filter()) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                            "confine: bwrap needs a system call filter to "
                            "keep the box out of your kernel keyrings, and "
                            "this kernel or this build (x86_64 and aarch64 "
                            "only) has none");
        return FALSE;
    }

    return TRUE;
}

gboolean
clawt_sandbox_path_is_allowed(ClawtSandbox *self, const gchar *path)
{
    g_autofree gchar *resolved = NULL;
    guint i;

    g_return_val_if_fail(CLAWT_IS_SANDBOX(self), FALSE);

    ensure_resolved(self);

    if (path == NULL)
        return TRUE;

    if (self->mode == CLAWT_CONFINE_NONE)
        return TRUE;

    resolved = sandbox_normalize(self, path);

    /*
     * Denials are checked first and win outright, so ~/.ssh stays out even
     * when all of ~ has been allowed.  Ordering it the other way would make
     * a broad allow silently defeat every specific deny.
     */
    for (i = 0; i < self->deny_paths->len; i++) {
        if (clawt_path_is_within(resolved, g_ptr_array_index(self->deny_paths, i)))
            return FALSE;
    }

    if (self->root != NULL && clawt_path_is_within(resolved, self->root))
        return TRUE;

    /*
     * Mounts are honoured in every mode.  Declaring one is an explicit
     * grant, and on a container the kernel would make it reachable --
     * refusing it here would mean the same config behaves differently
     * depending on the backend.
     */
    for (i = 0; i < self->mount_paths->len; i++) {
        if (clawt_path_is_within(resolved,
                                 g_ptr_array_index(self->mount_paths, i)))
            return TRUE;
    }

    if (self->mode == CLAWT_CONFINE_WORKSPACE)
        return FALSE;

    for (i = 0; i < self->allow_paths->len; i++) {
        if (clawt_path_is_within(resolved, g_ptr_array_index(self->allow_paths, i)))
            return TRUE;
    }

    return FALSE;
}

const gchar *
clawt_sandbox_get_root(ClawtSandbox *self)
{
    g_return_val_if_fail(CLAWT_IS_SANDBOX(self), NULL);

    ensure_resolved(self);

    return self->root;
}

gboolean
clawt_sandbox_path_grant(ClawtSandbox *self,
                         const gchar  *path,
                         gboolean     *out_writable)
{
    g_autofree gchar *resolved = NULL;
    gsize best = 0;
    gboolean found = FALSE;
    gboolean writable = FALSE;
    guint i;

    if (out_writable != NULL)
        *out_writable = FALSE;

    g_return_val_if_fail(CLAWT_IS_SANDBOX(self), FALSE);

    ensure_resolved(self);

    if (path == NULL || self->mode == CLAWT_CONFINE_NONE)
        return FALSE;

    if (!clawt_sandbox_path_is_allowed(self, path))
        return FALSE;

    resolved = sandbox_normalize(self, path);

/*
 * The longest grant containing the path is the one that decides its
 * mode, as bwrap applies them general to specific; on a tie, read-only.
 */
#define CONSIDER(grant, grant_writable)                                     \
    do {                                                                    \
        const gchar *g_ = (grant);                                          \
        gsize len_ = (g_ != NULL) ? strlen(g_) : 0;                         \
                                                                            \
        if (g_ != NULL && clawt_path_is_within(resolved, g_) &&             \
            (!found || len_ > best ||                                       \
             (len_ == best && !(grant_writable)))) {                        \
            found = TRUE;                                                   \
            best = len_;                                                    \
            writable = (grant_writable);                                    \
        }                                                                   \
    } while (0)

    CONSIDER(self->root, TRUE);

    for (i = 0; i < self->mount_paths->len; i++)
        CONSIDER(g_ptr_array_index(self->mount_paths, i),
                 i < self->mount_writable->len &&
                 g_array_index(self->mount_writable, gboolean, i));

    if (self->mode != CLAWT_CONFINE_WORKSPACE) {
        for (i = 0; i < self->allow_paths->len; i++)
            CONSIDER(g_ptr_array_index(self->allow_paths, i), TRUE);
    }

#undef CONSIDER

    if (out_writable != NULL)
        *out_writable = writable;

    return found;
}

/*
 * Whether an argument looks like a path worth checking.
 *
 * Deliberately conservative: anything holding a "/" is treated as a path.
 * A false positive costs a refused command with a clear reason; a false
 * negative lets a path through unchecked, which is the failure that
 * matters.
 */
static gboolean
argument_looks_like_a_path(const gchar *argument)
{
    if (argument == NULL || *argument == '\0')
        return FALSE;

    /*
     * Options are not paths, though "--file=/etc/x" contains one -- and so
     * does "-C~" or "-C..", which name a directory with no slash in it
     * (VENTURE #787).
     */
    if (argument[0] == '-')
        return strchr(argument, '/') != NULL ||
               strchr(argument, '~') != NULL ||
               (argument[1] != '-' && argument[1] != '\0' &&
                (g_strcmp0(argument + 2, "..") == 0 ||
                 g_strcmp0(argument + 2, ".") == 0));

    /*
     * "." and ".." are paths with no separator in them.  Treating them as
     * ordinary words meant `tar -cf loot.tar ..` was never checked at
     * all: every argument was in bounds, and the command still archived
     * the parent of the confined directory.
     */
    if (g_strcmp0(argument, "..") == 0 || g_strcmp0(argument, ".") == 0)
        return TRUE;

    return strchr(argument, '/') != NULL || argument[0] == '~';
}

/* Whether a value glued to an option names a path. */
static gboolean
value_is_a_path(const gchar *value)
{
    return value != NULL && *value != '\0' &&
           (strchr(value, '/') != NULL || value[0] == '~' ||
            g_strcmp0(value, ".") == 0 || g_strcmp0(value, "..") == 0);
}

/*
 * Every path an argument may name, so the check sees each of them rather
 * than the argument whole.
 *
 * "--option=/some/path" names what follows the "=".  A short option may
 * carry its value glued on -- "-C~/secret", "-o/etc/x", "-t/tmp" -- and
 * that value used to be checked as part of the whole word, a relative
 * path starting "-C", which was judged in bounds while the program
 * opened ~/secret (VENTURE #787).  So the value after the option letter
 * is a candidate too, and so is one after a short bundle of flags
 * ("-xvf/etc/x"), up to three letters long: a longer run of letters
 * before the slash is a value of its own ("-Iinclude/foo") and is
 * already a candidate as the value after the first letter.
 *
 * Returns: (transfer container): pointers into @argument
 */
static GPtrArray *
path_candidates(const gchar *argument)
{
    GPtrArray *out = g_ptr_array_new();
    const gchar *equals;
    const gchar *start;
    const gchar *p;

    if (argument[0] != '-') {
        g_ptr_array_add(out, (gpointer)argument);
        return out;
    }

    equals = strchr(argument, '=');

    if (equals != NULL && equals[1] != '\0')
        g_ptr_array_add(out, (gpointer)(equals + 1));

    if (argument[1] == '-' || argument[1] == '\0')
        return out;

    if (value_is_a_path(argument + 2))
        g_ptr_array_add(out, (gpointer)(argument + 2));

    start = NULL;
    for (p = argument + 1; *p != '\0'; p++) {
        if (*p == '/' || *p == '~') {
            start = p;
            break;
        }

        if (!g_ascii_isalpha(*p))
            break;
    }

    if (start != NULL && start - argument > 2 && start - argument <= 4)
        g_ptr_array_add(out, (gpointer)start);

    /* Nothing recognisable: the word itself, as before. */
    if (out->len == 0)
        g_ptr_array_add(out, (gpointer)argument);

    return out;
}

/*
 * Whether this argument tells a shell that the next one is a command.
 *
 * An exact match on "-c" is not enough: a shell accepts bundled short
 * options, so `bash -lc 'sudo id'` runs the same command and used to
 * sail straight past this check -- with the payload never tokenised, the
 * top-level scan could not see the `sudo` inside it either.
 */
static gboolean
is_shell_command_flag(const gchar *argument)
{
    if (argument == NULL || argument[0] != '-' || argument[1] == '\0')
        return FALSE;

    /* A long option: only "--command" means the same thing. */
    if (argument[1] == '-')
        return g_strcmp0(argument, "--command") == 0;

    return strchr(argument + 1, 'c') != NULL;
}

static gboolean
check_escalation(ClawtSandbox        *self,
                 const gchar * const *argv,
                 GError             **error)
{
    gsize i;

    if (self->allow_sudo)
        return TRUE;

    for (i = 0; argv[i] != NULL; i++) {
        g_autofree gchar *resolved = NULL;

        /* A file tool's data is not a command (VENTURE #1002). */
        if (clawt_computer_files_classify(argv, i) != CLAWT_FILE_WORD_COMMAND)
            continue;

        /*
         * The name as written and the name it really resolves to are both
         * checked.  A symlink called "notsudo" pointing at /usr/bin/sudo
         * still executes the setuid binary, so matching only the spelling
         * in argv makes the block trivial to walk around.
         */
        resolved = sandbox_normalize(self, argv[i]);

        if (!basename_matches(argv[i], escalation_commands) &&
            !basename_matches(resolved, escalation_commands))
            continue;

        /*
         * Named rather than merely refused.  An agent told "permission
         * denied" will try three other ways to escalate; an agent told
         * sudo is off will do something else.
         */
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                    "'%s' is not permitted: this agent runs with "
                    "allow_sudo: false, so it cannot escalate privilege",
                    argv[i]);
        return FALSE;
    }

    return TRUE;
}

gboolean
clawt_sandbox_check_argv(ClawtSandbox        *self,
                         const gchar * const *argv,
                         GError             **error)
{
    gsize i;

    g_return_val_if_fail(CLAWT_IS_SANDBOX(self), FALSE);
    g_return_val_if_fail(argv != NULL && argv[0] != NULL, FALSE);

    ensure_resolved(self);

    if (!check_escalation(self, argv, error))
        return FALSE;

    /*
     * A shell's -c argument is another command, and it gets the same
     * treatment.  Refusing `sudo id` while allowing `sh -c 'sudo id'` would
     * be theatre.
     */
    if (basename_matches(argv[0], shell_commands)) {
        for (i = 1; argv[i] != NULL; i++) {
            g_auto(GStrv) inner = NULL;

            if (!is_shell_command_flag(argv[i]) || argv[i + 1] == NULL)
                continue;

            if (!g_shell_parse_argv(argv[i + 1], NULL, &inner, NULL)) {
                /*
                 * A command string that cannot be tokenised is refused
                 * rather than skipped.  It used to be waved through, so
                 * anything with a quirk of quoting bypassed the scan
                 * entirely by being unparseable.
                 */
                g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                            "that shell command could not be read well "
                            "enough to check: %s", argv[i + 1]);
                return FALSE;
            }

            if (!clawt_sandbox_check_argv(self,
                                          (const gchar * const *)inner,
                                          error))
                return FALSE;
        }
    }

    /*
     * bwrap constrains the process itself, so the argument scan would only
     * add false refusals on top of a real boundary.
     */
    if (self->mode == CLAWT_CONFINE_NONE || self->mode == CLAWT_CONFINE_BWRAP)
        return TRUE;

    for (i = 1; argv[i] != NULL; i++) {
        const gchar *candidate;

        g_autoptr(GPtrArray) candidates = NULL;
        guint c;

        if (clawt_computer_files_classify(argv, i) == CLAWT_FILE_WORD_TEXT ||
            !argument_looks_like_a_path(argv[i]))
            continue;

        candidates = path_candidates(argv[i]);

        for (c = 0; c < candidates->len; c++) {
            candidate = g_ptr_array_index(candidates, c);

            if (clawt_sandbox_path_is_allowed(self, candidate))
                continue;

            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                        "'%s' is outside what this agent may reach",
                        candidate);
            return FALSE;
        }
    }

    return TRUE;
}

/*
 * Whether a denied path is inside anything the sandbox binds.
 *
 * Only those need an operation: bwrap starts from nothing, so a path
 * outside every bind is already unreachable and covering it would mean
 * creating the mount point that makes it exist.
 */
static gboolean
bwrap_path_is_visible(ClawtSandbox *self, const gchar *path)
{
    guint i;

    if (path == NULL || *path == '\0')
        return FALSE;

    /*
     * /usr and /etc are bound read-only for every bwrap sandbox, so a
     * denial naming something under them is a denial of something that
     * is there.
     */
    if (clawt_path_is_within(path, "/usr") ||
        clawt_path_is_within(path, "/etc"))
        return TRUE;

    if (self->root != NULL && clawt_path_is_within(path, self->root))
        return TRUE;

    for (i = 0; i < self->allow_paths->len; i++) {
        if (clawt_path_is_within(path, g_ptr_array_index(self->allow_paths,
                                                         i)))
            return TRUE;
    }

    /*
     * Mounts too, now that they are bound: a denial under one names
     * something the sandbox really does contain, and skipping it as
     * "already absent" left it reachable.
     */
    for (i = 0; i < self->mount_paths->len; i++) {
        if (clawt_path_is_within(path, g_ptr_array_index(self->mount_paths,
                                                         i)))
            return TRUE;
    }

    return FALSE;
}

/*
 * Whether something of @path's name is in the box through a path bound
 * somewhere else: ~/.grok/bin/grok, a link in the login's own `bin`.
 * bwrap refuses to make a link where there is a different one.
 */
static gboolean
sandbox_bind_holds(ClawtSandbox *self, const gchar *path)
{
    const gchar *source = NULL;
    const gchar *dest = NULL;
    g_autofree gchar *held = NULL;
    struct stat st;
    guint i;

    /* The deepest one is the one that shows. */
    for (i = 0; i < self->bind_dests->len; i++) {
        const gchar *here = g_ptr_array_index(self->bind_dests, i);

        if (!clawt_path_is_within(path, here) ||
            (dest != NULL && strlen(here) < strlen(dest)))
            continue;

        dest = here;
        source = g_ptr_array_index(self->bind_sources, i);
    }

    if (dest == NULL || strlen(path) <= strlen(dest))
        return FALSE;

    held = g_strconcat(source, path + strlen(dest), NULL);

    return lstat(held, &st) == 0;
}

/* One bind of a box, for sorting before it is written out. */
typedef struct {
    gchar    *source;
    gchar    *dest;
    gboolean  writable;
    guint     depth;
    guint     order;
} SandboxBind;

static SandboxBind *
sandbox_bind_new(const gchar *source, const gchar *dest, gboolean writable)
{
    SandboxBind *bind = g_new0(SandboxBind, 1);
    const gchar *p;

    bind->source = g_strdup(source);
    bind->dest = g_strdup(dest);
    bind->writable = writable;

    /* Components, not characters: "/a/bb" is not inside "/a/b". */
    for (p = dest; *p != '\0'; p++) {
        if (*p == '/' && p[1] != '/' && p[1] != '\0')
            bind->depth++;
    }

    return bind;
}

static void
sandbox_bind_free(gpointer data)
{
    SandboxBind *bind = data;

    g_free(bind->source);
    g_free(bind->dest);
    g_free(bind);
}

static gint
sandbox_bind_compare(gconstpointer a, gconstpointer b)
{
    const SandboxBind *x = *(const SandboxBind * const *)a;
    const SandboxBind *y = *(const SandboxBind * const *)b;

    if (x->depth != y->depth)
        return (x->depth < y->depth) ? -1 : 1;

    /* The same place twice: read-only last, so it is the one that holds. */
    if (g_strcmp0(x->dest, y->dest) == 0 && x->writable != y->writable)
        return x->writable ? -1 : 1;

    /* Otherwise as declared: g_ptr_array_sort() is not stable. */
    return (x->order < y->order) ? -1 : (x->order > y->order) ? 1 : 0;
}

/* General to specific, ties in the order they were declared. */
static void
sandbox_binds_sort(GPtrArray *binds)
{
    guint i;

    for (i = 0; i < binds->len; i++)
        ((SandboxBind *)g_ptr_array_index(binds, i))->order = i;

    g_ptr_array_sort(binds, sandbox_bind_compare);
}

/*
 * Every path this box binds besides /usr and /etc, in the order they are
 * applied: the last one holding a place is the one that shows there.
 */
static GPtrArray *
sandbox_binds(ClawtSandbox *self)
{
    g_autoptr(GPtrArray) binds =
        g_ptr_array_new_with_free_func(sandbox_bind_free);
    guint i;

    if (self->root != NULL) {
        g_autofree gchar *bound = mutated(self,
                                          CLAWT_SANDBOX_MUTATE_WIDEN_ROOT)
            ? g_path_get_dirname(self->root) : g_strdup(self->root);

        g_ptr_array_add(binds, sandbox_bind_new(bound, bound, TRUE));
    }

    for (i = 0; i < self->allow_paths->len; i++) {
        const gchar *path = g_ptr_array_index(self->allow_paths, i);

        g_ptr_array_add(binds, sandbox_bind_new(path, path, TRUE));
    }

    /*
     * Each path bound somewhere else: a mount of a path beneath one
     * of these (the CLI's own program, installed under its login
     * directory) is deeper, so it is bound over it rather than
     * hidden by it.
     */
    for (i = 0; i < self->bind_sources->len; i++)
        g_ptr_array_add(binds, sandbox_bind_new(
            g_ptr_array_index(self->bind_sources, i),
            g_ptr_array_index(self->bind_dests, i),
            g_array_index(self->bind_writable, gboolean, i)));

    /*
     * And the mounts, which used to be bound nowhere.
     *
     * clawt_sandbox_path_is_allowed() honours a mount in every mode
     * -- "declaring one is an explicit grant" -- and this wall was
     * built without a door for it, so under `confine: bwrap` the
     * argument check passed the path, clawt_computer_describe_mounts()
     * told the agent it was there, and the sandbox did not contain it
     * at all.  `computer.exchange` is on by default, so that was
     * every bwrap agent ever handed a file: "No such file or
     * directory", which reads as the exchange being broken rather
     * than as a mount that was never applied.  The identical shape as
     * the deny_paths gap below, one list along.
     *
     * Read-only when the operator wrote `mode: ro`, because a grant
     * bound wider than it was declared is the one direction that
     * costs something.
     */
    for (i = 0; i < self->mount_paths->len; i++) {
        const gchar *path = g_ptr_array_index(self->mount_paths, i);
        gboolean writable = (i < self->mount_writable->len)
            ? g_array_index(self->mount_writable, gboolean, i) : FALSE;

        if (mutated(self, CLAWT_SANDBOX_MUTATE_RO_WRITABLE))
            writable = TRUE;

        g_ptr_array_add(binds, sandbox_bind_new(path, path, writable));
    }

    if (!mutated(self, CLAWT_SANDBOX_MUTATE_UNSORTED_BINDS))
        sandbox_binds_sort(binds);

    return g_steal_pointer(&binds);
}

/*
 * The places in the box where the host's @path shows and has to be
 * covered, as an array of box paths.
 *
 * A denial names a path on the host, and a bind may show it somewhere
 * else, so each bind is followed from what it brings in to where it puts
 * it.  Asking only whether the box has something at the same name let a
 * path bound by clawt_sandbox_add_bind_to() through: the one kind of bind
 * bwrap_path_is_visible() does not list.
 *
 * Empty for a path that is not there.  There is nothing to hide, and
 * bwrap makes the mount point it is given: in a writable bind that was a
 * file left on the host, and in a read-only one a box that would not
 * start.  Any other failure to look still covers it.
 */
static GPtrArray *
sandbox_denied_places(ClawtSandbox *self, const gchar *path)
{
    GPtrArray *places = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GPtrArray) binds = NULL;
    struct stat st;
    guint i;

    if (path == NULL || *path == '\0' ||
        (lstat(path, &st) != 0 && (errno == ENOENT || errno == ENOTDIR)))
        return places;

    if (bwrap_path_is_visible(self, path))
        g_ptr_array_add(places, g_strdup(path));

    binds = sandbox_binds(self);

    for (i = 0; i < binds->len; i++) {
        const SandboxBind *bind = g_ptr_array_index(binds, i);
        const SandboxBind *top = NULL;
        g_autofree gchar *place = NULL;
        guint j;

        if (!clawt_path_is_within(path, bind->source))
            continue;

        place = g_strconcat(bind->dest, path + strlen(bind->source), NULL);

        for (j = 0; j < binds->len; j++) {
            const SandboxBind *other = g_ptr_array_index(binds, j);

            if (clawt_path_is_within(place, other->dest))
                top = other;
        }

        /* Hidden by a deeper bind of something else, or listed already. */
        if (top != bind ||
            g_ptr_array_find_with_equal_func(places, place, g_str_equal,
                                             NULL))
            continue;

        g_ptr_array_add(places, g_steal_pointer(&place));
    }

    return places;
}

GStrv
clawt_sandbox_wrap_argv(ClawtSandbox *self, const gchar * const *argv)
{
    return clawt_sandbox_wrap_argv_in(self, argv, NULL);
}

GStrv
clawt_sandbox_wrap_argv_in(ClawtSandbox        *self,
                           const gchar * const *argv,
                           const gchar         *working_dir)
{
    GPtrArray *out;
    guint i;
    gsize j;

    g_return_val_if_fail(CLAWT_IS_SANDBOX(self), NULL);
    g_return_val_if_fail(argv != NULL, NULL);

    ensure_resolved(self);

    if (self->mode != CLAWT_CONFINE_BWRAP) {
        out = g_ptr_array_new_with_free_func(g_free);

        for (j = 0; argv[j] != NULL; j++)
            g_ptr_array_add(out, g_strdup(argv[j]));

        g_ptr_array_add(out, NULL);
        return (GStrv)g_ptr_array_free(out, FALSE);
    }

    out = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(out, g_strdup("bwrap"));

    /*
     * Abstract unix sockets belong to the network namespace, so a box
     * that keeps the host's network -- every agent-CLI box, and an exec
     * box with allow_network -- could connect to any of them: an X
     * server that trusts the local user (Xvfb, `xhost +si:localuser`)
     * among them, which is every keystroke and every window.  bwrap
     * cannot close that, and a Landlock scope can: clawt_sandbox_enter()
     * applies it in the child.  Asked for in every bwrap box, networked
     * or not, so the protection does not depend on a second one.
     */
    self->scope_abstract = FALSE;

    if (!mutated(self, CLAWT_SANDBOX_MUTATE_SHARE_ABSTRACT)) {
        g_autofree gchar *bwrap = g_find_program_in_path("bwrap");
        struct stat st;
        gboolean setuid_bwrap = (bwrap != NULL && stat(bwrap, &st) == 0 &&
                                 (st.st_mode & S_ISUID) != 0);

        if (clawt_sandbox_can_scope_abstract_sockets() && !setuid_bwrap) {
            self->scope_abstract = TRUE;
        } else if (self->allow_network) {
            static gsize said = 0;

            if (g_once_init_enter(&said)) {
                g_message("a networked bubblewrap box can reach the host's "
                          "abstract unix sockets here (%s): Landlock ABI 6, "
                          "Linux 6.12, is what closes them",
                          setuid_bwrap ? "bwrap is setuid"
                                       : "the kernel has no Landlock scopes");
                g_once_init_leave(&said, 1);
            }
        }
    }

    /*
     * A minimal read-only system, then exactly what the agent was granted.
     * Starting from nothing and adding is the only order that fails safe:
     * starting from everything and removing means each new thing on the
     * host is reachable until somebody remembers to exclude it.
     */
    g_ptr_array_add(out, g_strdup("--ro-bind"));
    g_ptr_array_add(out, g_strdup("/usr"));
    g_ptr_array_add(out, g_strdup("/usr"));
    g_ptr_array_add(out, g_strdup("--ro-bind"));
    g_ptr_array_add(out, g_strdup("/etc"));
    g_ptr_array_add(out, g_strdup("/etc"));
    g_ptr_array_add(out, g_strdup("--symlink"));
    g_ptr_array_add(out, g_strdup("usr/bin"));
    g_ptr_array_add(out, g_strdup("/bin"));
    g_ptr_array_add(out, g_strdup("--symlink"));
    g_ptr_array_add(out, g_strdup("usr/lib"));
    g_ptr_array_add(out, g_strdup("/lib"));
    g_ptr_array_add(out, g_strdup("--symlink"));
    g_ptr_array_add(out, g_strdup("usr/lib64"));
    g_ptr_array_add(out, g_strdup("/lib64"));

    g_ptr_array_add(out, g_strdup("--proc"));
    g_ptr_array_add(out, g_strdup("/proc"));
    g_ptr_array_add(out, g_strdup("--dev"));
    g_ptr_array_add(out, g_strdup("/dev"));

    /*
     * Your kernel keyrings: the calls that reach them, and the list of
     * what is in them, which names every key.  bwrap puts the filter on
     * last, just before the command, and does not run it without.
     */
    self->filter_calls = !mutated(self, CLAWT_SANDBOX_MUTATE_SHARE_KEYRINGS);
    if (self->filter_calls) {
        g_ptr_array_add(out, g_strdup("--seccomp"));
        g_ptr_array_add(out, g_strdup_printf("%d", SANDBOX_FILTER_FD));
    }
    if (!mutated(self, CLAWT_SANDBOX_MUTATE_SHARE_KEY_NAMES) &&
        g_file_test("/proc/keys", G_FILE_TEST_EXISTS)) {
        g_ptr_array_add(out, g_strdup("--ro-bind"));
        g_ptr_array_add(out, g_strdup("/dev/null"));
        g_ptr_array_add(out, g_strdup("/proc/keys"));
    }
    if (mutated(self, CLAWT_SANDBOX_MUTATE_SHARE_TMP)) {
        g_ptr_array_add(out, g_strdup("--bind"));
        g_ptr_array_add(out, g_strdup("/tmp"));
        g_ptr_array_add(out, g_strdup("/tmp"));
    } else {
        g_ptr_array_add(out, g_strdup("--tmpfs"));
        g_ptr_array_add(out, g_strdup("/tmp"));
    }

    /*
     * Name resolution, when the box has a network to resolve on.
     *
     * /etc is bound, but on a systemd-resolved host /etc/resolv.conf is
     * a symlink into /run, which is not -- so a networked box could
     * reach any address and look up none, and an AI CLI inside it
     * reported its provider as unreachable.  Only the one file the link
     * names is bound, read-only, and only when it is outside what is
     * already there; `-try` because a host with no resolver at all is
     * not a reason to refuse the box.
     */
    if (self->allow_network) {
        g_autofree gchar *resolv = clawt_canonicalize_missing(
            "/etc/resolv.conf");

        if (resolv != NULL && !clawt_path_is_within(resolv, "/etc") &&
            !clawt_path_is_within(resolv, "/usr") &&
            g_file_test(resolv, G_FILE_TEST_IS_REGULAR)) {
            g_ptr_array_add(out, g_strdup("--ro-bind-try"));
            g_ptr_array_add(out, g_strdup(resolv));
            g_ptr_array_add(out, g_strdup(resolv));
        }
    }

    /*
     * A private home, before any bind, because bwrap applies operations
     * in order and a tmpfs mounted after a bind beneath it would cover
     * the bind: the workspace and the CLI's login directory usually live
     * under $HOME, and are brought back on top of this below.
     *
     * The runtime directory comes with it, empty and 0700, so the
     * sockets bound back into it have somewhere to be and the CLI has a
     * $XDG_RUNTIME_DIR it can write -- see
     * clawt_sandbox_wrap_environment(), which points it there.
     */
    if (mutated(self, CLAWT_SANDBOX_MUTATE_SHARE_HOME)) {
        const gchar *home = (self->private_home != NULL)
            ? self->private_home : g_get_home_dir();

        g_ptr_array_add(out, g_strdup("--bind"));
        g_ptr_array_add(out, g_strdup(home));
        g_ptr_array_add(out, g_strdup(home));
    } else if (self->private_home != NULL) {
        g_ptr_array_add(out, g_strdup("--tmpfs"));
        g_ptr_array_add(out, g_strdup(self->private_home));
    }

    if (self->private_home != NULL) {
        g_ptr_array_add(out, g_strdup("--perms"));
        g_ptr_array_add(out, g_strdup("0700"));
        g_ptr_array_add(out, g_strdup("--dir"));
        g_ptr_array_add(out, g_strdup(sandbox_runtime_dir()));
    }

    /*
     * Every bind, in one list sorted from general to specific (VENTURE
     * #753, #788), because bwrap applies them in order and a later bind
     * covers whatever an earlier one put beneath it.  They used to go out
     * by kind and then in the order declared -- the root, the allowed
     * paths, the daemon's binds, the mounts -- so `[{~/proj/keys ro},
     * {~/proj rw}]` left the keys writable, and a read-only mount above
     * the workspace made the workspace read-only.  Sorted by depth, a
     * parent always comes before what is inside it; at the same path the
     * read-only bind comes last, so it is the one that stands.
     */
    {
        g_autoptr(GPtrArray) binds = sandbox_binds(self);

        for (i = 0; i < binds->len; i++) {
            SandboxBind *bind = g_ptr_array_index(binds, i);

            g_ptr_array_add(out, g_strdup(bind->writable ? "--bind"
                                                         : "--ro-bind"));
            g_ptr_array_add(out, g_strdup(bind->source));
            g_ptr_array_add(out, g_strdup(bind->dest));
        }
    }

    /* Canonical, as the binds are: a link to it may not be in the box. */
    if (working_dir != NULL) {
        g_ptr_array_add(out, g_strdup("--chdir"));
        g_ptr_array_add(out, clawt_canonicalize_missing(working_dir));
    } else if (self->root != NULL) {
        g_ptr_array_add(out, g_strdup("--chdir"));
        g_ptr_array_add(out, g_strdup(self->root));
    }

    /*
     * The names programs are called by, after the binds that hold their
     * targets.  A link whose directory a bind already brought in is
     * there with it, and bwrap refuses to make a symlink over a file
     * that exists.
     */
    for (i = 0; i + 1 < self->symlinks->len; i += 2) {
        const gchar *link = g_ptr_array_index(self->symlinks, i);
        const gchar *target = g_ptr_array_index(self->symlinks, i + 1);
        g_autofree gchar *parent = g_path_get_dirname(link);

        if (bwrap_path_is_visible(self, parent) ||
            sandbox_bind_holds(self, link))
            continue;

        g_ptr_array_add(out, g_strdup("--symlink"));
        g_ptr_array_add(out, g_strdup(target));
        g_ptr_array_add(out, g_strdup(link));
    }

    /*
     * Denials last, because bwrap applies its operations in order and a
     * deny is only ever about something an earlier bind brought in.
     *
     * They used to be emitted nowhere at all.  clawt_sandbox_check_argv()
     * returns early for this mode -- rightly, since scanning arguments
     * for paths is a guess and bwrap is a wall -- and the wall was built
     * without the denials in it, so `deny_paths` was inert in the one
     * mode documented as the strongest.  `allow_paths: [~]` with
     * `deny_paths: [~/.ssh]` bound the whole home directory read-write
     * and put nothing over the key, while clawt_sandbox_describe() told
     * the agent ~/.ssh was off-limits and the schema told the operator
     * the same.  The allowlist mode had honoured denials the whole time,
     * which is what made the gap invisible: the two modes were tested
     * with the same config and only one of them was lying.
     *
     * A directory is covered with an empty tmpfs and a file with
     * /dev/null, because the mount has to be something: bwrap cannot
     * unmount a subtree of a bind.  A denial naming a path that is not
     * in the sandbox at all needs no operation -- it is already absent,
     * which is the whole of what the denial asked for.  It is covered at
     * every place a bind shows it; see sandbox_denied_places().
     */
    for (i = 0; i < self->deny_paths->len; i++) {
        const gchar *path = g_ptr_array_index(self->deny_paths, i);
        g_autoptr(GPtrArray) places = NULL;
        gboolean is_dir;
        guint k;

        if (mutated(self, CLAWT_SANDBOX_MUTATE_SKIP_DENIALS))
            break;

        places = sandbox_denied_places(self, path);
        is_dir = g_file_test(path, G_FILE_TEST_IS_DIR);

        for (k = 0; k < places->len; k++) {
            const gchar *place = g_ptr_array_index(places, k);

            if (is_dir) {
                g_ptr_array_add(out, g_strdup("--tmpfs"));
                g_ptr_array_add(out, g_strdup(place));
            } else {
                g_ptr_array_add(out, g_strdup("--ro-bind"));
                g_ptr_array_add(out, g_strdup("/dev/null"));
                g_ptr_array_add(out, g_strdup(place));
            }
        }
    }

    if (!self->allow_network &&
        !mutated(self, CLAWT_SANDBOX_MUTATE_SHARE_NET))
        g_ptr_array_add(out, g_strdup("--unshare-net"));

    /*
     * The sandbox dies with the daemon.  Without this a bwrap child
     * outlives a crashed daemon and keeps whatever it was doing, with
     * nothing left to stop it.
     */
    g_ptr_array_add(out, g_strdup("--die-with-parent"));

    if (!mutated(self, CLAWT_SANDBOX_MUTATE_SHARE_PID))
        g_ptr_array_add(out, g_strdup("--unshare-pid"));

    /*
     * Its own session, so the box has no controlling terminal: with one,
     * TIOCSTI (where the kernel still allows it) types into the shell the
     * daemon was started from.
     */
    if (!mutated(self, CLAWT_SANDBOX_MUTATE_SHARE_SESSION))
        g_ptr_array_add(out, g_strdup("--new-session"));

    g_ptr_array_add(out, g_strdup("--"));

    for (j = 0; argv[j] != NULL; j++)
        g_ptr_array_add(out, g_strdup(argv[j]));

    g_ptr_array_add(out, NULL);

    return (GStrv)g_ptr_array_free(out, FALSE);
}

gchar *
clawt_sandbox_describe(ClawtSandbox *self)
{
    GString *out;
    guint i;

    g_return_val_if_fail(CLAWT_IS_SANDBOX(self), NULL);

    ensure_resolved(self);

    out = g_string_new(NULL);

    /*
     * Everything below but the last two cases describes the box around
     * clawtilla_computer_exec, so an agent without that tool is told
     * only about its own.
     */
    if (self->exec_withheld) {
        if (self->agent_confined)
            g_string_append(out,
                "Your own Bash, Read and Write tools are confined, in a "
                "bubblewrap sandbox that holds your workspace and what "
                "your configuration grants; a path missing there is "
                "missing on purpose.");
        else if (self->mode == CLAWT_CONFINE_NONE)
            g_string_append(out,
                "You are running on the host with no restrictions.");

        return g_string_free(out, FALSE);
    }

    switch (self->mode) {
    case CLAWT_CONFINE_NONE:
        /*
         * With runtime.confine the agent's own process is in a box, so
         * "no restrictions" can only be said of the computer's tool.
         */
        g_string_append(out, self->agent_confined
            ? "Commands you run with clawtilla_computer_exec have no "
              "restrictions."
            : "You are running on the host with no restrictions.");
        break;

    case CLAWT_CONFINE_WORKSPACE:
        g_string_append_printf(out,
            "Commands you run with clawtilla_computer_exec are confined to "
            "%s; one naming a path outside it is refused.",
            self->root != NULL ? self->root : "your workspace");
        break;

    case CLAWT_CONFINE_ALLOWLIST:
        g_string_append_printf(out,
            "Commands you run with clawtilla_computer_exec are confined to "
            "%s", self->root != NULL ? self->root : "your workspace");

        for (i = 0; i < self->allow_paths->len; i++)
            g_string_append_printf(out, ", %s",
                                   (const gchar *)
                                   g_ptr_array_index(self->allow_paths, i));

        g_string_append(out,
            ". One naming a path outside those is refused.");
        break;

    case CLAWT_CONFINE_BWRAP:
        g_string_append_printf(out,
            "Commands you run with clawtilla_computer_exec go through a "
            "bubblewrap sandbox. Writable there: %s",
            self->root != NULL ? self->root : "your workspace");

        for (i = 0; i < self->allow_paths->len; i++)
            g_string_append_printf(out, ", %s",
                                   (const gchar *)
                                   g_ptr_array_index(self->allow_paths, i));

        g_string_append(out, ". The rest of the filesystem is read-only or "
                             "absent inside it.");
        break;

    default:
        break;
    }

    if (self->deny_paths->len > 0) {
        g_string_append(out, " Explicitly off-limits:");

        for (i = 0; i < self->deny_paths->len; i++)
            g_string_append_printf(out, "%s %s", i > 0 ? "," : "",
                                   (const gchar *)
                                   g_ptr_array_index(self->deny_paths, i));

        g_string_append_c(out, '.');
    }

    if (!self->allow_network && self->mode == CLAWT_CONFINE_BWRAP)
        g_string_append(out, " You have no network access.");

    /*
     * Said out loud, because the header of this file says a confinement
     * mode people believe is stronger than it is, is worse than none --
     * and a remote one is weaker than the local one wearing the same
     * name.  Nothing here can follow a symlink on the other machine, so
     * the check is on the text of the path and stops there.
     */
    if (self->remote && self->mode != CLAWT_CONFINE_NONE) {
        g_string_append(out,
            " That check reads the paths in your command and nothing "
            "else: it is on another machine, so a symlink over there is "
            "not something clawtilla can follow. Write absolute paths -- "
            "\"~\" is your remote account's home and cannot be resolved "
            "from here, so a command naming one is refused.");
    }

    /*
     * Saying so plainly saves an agent three turns discovering it by trial,
     * and stops it reporting a policy refusal as a broken tool.
     */
    if (!self->allow_sudo)
        g_string_append(out, " You cannot use sudo or otherwise escalate "
                             "privilege.");

    /*
     * Every sentence above is about clawtilla_computer_exec, and it now
     * says so -- it used to open "You are running on the host inside a
     * bubblewrap sandbox", which is not true of the process reading it.
     * Unless runtime.confine says otherwise the agent's libreclaw child
     * is spawned unwrapped, so its own Bash, Read and Write reach the
     * whole filesystem as the daemon's user whatever this mode says.
     * That is the architecture (an agent's own tools run on the host;
     * only exec enters the computer), and the architecture being
     * deliberate is exactly why the description had to stop implying
     * otherwise: an agent told it is in a sandbox will believe a refusal
     * it never got, and an operator reading the same words will believe
     * deny_paths is protecting a key it is not.  When the agent *is*
     * confined (clawt_sandbox_set_agent_confined()) the sentence says
     * that instead, because the opposite would now be the lie.
     */
    if (self->agent_confined) {
        if (self->mode != CLAWT_CONFINE_NONE)
            g_string_append(out,
                " This applies to clawtilla_computer_exec.");

        g_string_append(out,
            " Your own Bash, Read and Write tools are confined "
            "separately, in a bubblewrap sandbox of their own that holds "
            "your workspace and what your configuration grants; a path "
            "missing there is missing on purpose.");
    }
    else if (self->mode != CLAWT_CONFINE_NONE)
        g_string_append(out,
            " This applies to clawtilla_computer_exec. Your own Bash, "
            "Read and Write tools run on the host outside it, so treat "
            "those paths as a rule you are asked to keep rather than one "
            "that will stop you.");

    return g_string_free(out, FALSE);
}

static void
clawt_sandbox_finalize(GObject *object)
{
    ClawtSandbox *self = CLAWT_SANDBOX(object);

    g_clear_pointer(&self->root, g_free);
    g_clear_pointer(&self->allow_paths, g_ptr_array_unref);
    g_clear_pointer(&self->mount_paths, g_ptr_array_unref);
    g_clear_pointer(&self->mount_writable, g_array_unref);
    g_clear_pointer(&self->deny_paths, g_ptr_array_unref);
    g_clear_pointer(&self->private_home, g_free);
    g_clear_pointer(&self->symlinks, g_ptr_array_unref);
    g_clear_pointer(&self->bind_sources, g_ptr_array_unref);
    g_clear_pointer(&self->bind_dests, g_ptr_array_unref);
    g_clear_pointer(&self->bind_writable, g_array_unref);
    g_mutex_clear(&self->resolve_lock);

    G_OBJECT_CLASS(clawt_sandbox_parent_class)->finalize(object);
}

static void
clawt_sandbox_class_init(ClawtSandboxClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = clawt_sandbox_finalize;
}

static void
clawt_sandbox_init(ClawtSandbox *self)
{
    self->allow_paths = g_ptr_array_new_with_free_func(g_free);
    self->mount_paths = g_ptr_array_new_with_free_func(g_free);
    self->mount_writable = g_array_new(FALSE, FALSE, sizeof(gboolean));
    self->deny_paths = g_ptr_array_new_with_free_func(g_free);
    self->symlinks = g_ptr_array_new_with_free_func(g_free);
    self->bind_sources = g_ptr_array_new_with_free_func(g_free);
    self->bind_dests = g_ptr_array_new_with_free_func(g_free);
    self->bind_writable = g_array_new(FALSE, FALSE, sizeof(gboolean));
    self->allow_network = TRUE;
    self->allow_sudo = FALSE;
    g_mutex_init(&self->resolve_lock);
}
