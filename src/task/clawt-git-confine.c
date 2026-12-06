/*
 * clawt-git-confine.c - Running git where a repository cannot reach out
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A Landlock ruleset is made in the parent, once, and only applied in the
 * child: between fork and exec nothing but async-signal-safe calls may
 * run, and landlock_restrict_self() on a ready ruleset is one syscall.
 * A seccomp filter goes on beside it, the same way: it is a static
 * program, installed with one prctl().
 *
 * What the two leave a confined process: reading what the caller names
 * and what git needs of the system, no writing, executing only git and
 * the ELF interpreter (ld.so) -- and ld.so is itself a launcher, so any
 * readable ELF can still run inside the confinement -- and no socket of
 * any kind (#149 round 3): Landlock alone leaves pathname UNIX sockets
 * reachable on kernels before ABI 9, so code run through ld.so could
 * reach the session bus or the daemon's own sockets.
 */

/* O_PATH. */
#define _GNU_SOURCE

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>

#include "clawtilla.h"
#include "task/clawt-git-confine.h"

/*
 * Landlock, spelled out here rather than taken from <linux/landlock.h>
 * (as clawt-sandbox.c does): a build host with older headers lacks the
 * later rights and the `scoped` member, and the kernel is what decides
 * which of them are real.  Each right below is only asked for when the
 * running kernel's ABI has it.
 */
#define LL_CREATE_RULESET_VERSION (1U << 0)
#define LL_RULE_PATH_BENEATH      (1)

#define LL_FS_EXECUTE     (1ULL << 0)
#define LL_FS_WRITE_FILE  (1ULL << 1)
#define LL_FS_READ_FILE   (1ULL << 2)
#define LL_FS_READ_DIR    (1ULL << 3)
#define LL_FS_REMOVE_DIR  (1ULL << 4)
#define LL_FS_REMOVE_FILE (1ULL << 5)
#define LL_FS_MAKE_CHAR   (1ULL << 6)
#define LL_FS_MAKE_DIR    (1ULL << 7)
#define LL_FS_MAKE_REG    (1ULL << 8)
#define LL_FS_MAKE_SOCK   (1ULL << 9)
#define LL_FS_MAKE_FIFO   (1ULL << 10)
#define LL_FS_MAKE_BLOCK  (1ULL << 11)
#define LL_FS_MAKE_SYM    (1ULL << 12)
#define LL_FS_REFER       (1ULL << 13)   /* ABI 2 */
#define LL_FS_TRUNCATE    (1ULL << 14)   /* ABI 3 */
#define LL_FS_IOCTL_DEV   (1ULL << 15)   /* ABI 5 */
#define LL_FS_RESOLVE_UNIX (1ULL << 16)  /* ABI 9 */

#define LL_NET_BIND_TCP    (1ULL << 0)   /* ABI 4 */
#define LL_NET_CONNECT_TCP (1ULL << 1)   /* ABI 4 */

#define LL_SCOPE_ABSTRACT_UNIX (1ULL << 0)   /* ABI 6 */
#define LL_SCOPE_SIGNAL        (1ULL << 1)   /* ABI 6 */

#define LL_FS_ABI1 ((1ULL << 13) - 1)
#define LL_FS_READ (LL_FS_READ_FILE | LL_FS_READ_DIR)

/* The fd the ruleset is handed to the child on; above stdio. */
#define CONFINE_CHILD_FD (3)

/* Status of a child that could not be confined: it never runs git. */
#define CONFINE_FAILED_STATUS (126)

/*
 * The seccomp filter's architecture: a syscall made under any other
 * (int 0x80 from 64-bit code, x32) kills the process, so the numbers
 * checked below are the only ones that can be asked for.  A build for an
 * architecture not named here has no filter, and git is not confined.
 */
#if defined(__x86_64__) && defined(AUDIT_ARCH_X86_64)
#define CONFINE_AUDIT_ARCH AUDIT_ARCH_X86_64
#elif defined(__aarch64__) && defined(AUDIT_ARCH_AARCH64)
#define CONFINE_AUDIT_ARCH AUDIT_ARCH_AARCH64
#endif

#if defined(CONFINE_AUDIT_ARCH) && defined(__NR_socket) && \
    defined(__NR_socketpair) && defined(SECCOMP_RET_KILL_PROCESS)
#define CONFINE_HAS_SECCOMP (1)

/*
 * The filter (#149 round 3).  socket() of every family is refused with
 * EACCES -- no reading git command opens a socket, and a socket is the
 * only way out of the confinement Landlock leaves on older kernels -- and
 * io_uring, which can make and connect a socket without socket(), is not
 * there (ENOSYS).  Everything else is allowed: the rest is Landlock's.
 *
 * socketpair() is refused the same way (#149 round 4).  A stream pair is
 * connected only to itself, but a datagram one is not: sendto() with a
 * sockaddr_un, or connect() to a new address, reaches any pathname
 * datagram socket where Landlock cannot resolve-check unix sockets (ABI
 * < 9), and any abstract one where it cannot scope them (ABI < 6).  No
 * reading git command makes a pair -- strace over every command
 * provenance runs found no socket(), socketpair() or connect() -- so
 * every type is refused rather than only the datagram ones.
 */
#ifdef __X32_SYSCALL_BIT
#define CONFINE_X32_CHECK \
	BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, __X32_SYSCALL_BIT, 0, 1), \
	BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
#else
#define CONFINE_X32_CHECK
#endif

#define CONFINE_DENY(nr, err) \
	BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (nr), 0, 1), \
	BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | ((err) & SECCOMP_RET_DATA)),

static struct sock_filter confine_filter[] = {
	/* The architecture first: a foreign one is killed. */
	BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
	BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, CONFINE_AUDIT_ARCH, 1, 0),
	BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),

	BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
	CONFINE_X32_CHECK
	CONFINE_DENY(__NR_socket, EACCES)
	CONFINE_DENY(__NR_socketpair, EACCES)
#ifdef __NR_io_uring_setup
	CONFINE_DENY(__NR_io_uring_setup, ENOSYS)
#endif
#ifdef __NR_io_uring_enter
	CONFINE_DENY(__NR_io_uring_enter, ENOSYS)
#endif
#ifdef __NR_io_uring_register
	CONFINE_DENY(__NR_io_uring_register, ENOSYS)
#endif
	BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
};

static struct sock_fprog confine_program = {
	(unsigned short)G_N_ELEMENTS(confine_filter),
	confine_filter,
};
#endif

/*
 * What a confined git may read of /etc, each only where it exists: the
 * loader's cache and preload list, the time zone, git's system-wide
 * attributes (blame reads them even with GIT_CONFIG_NOSYSTEM), and what a
 * user lookup needs when HOME is unset.  Found with strace over every
 * reading command provenance runs (#149 round 3); the rest of /etc,
 * including what an agent's own configuration could name, stays shut.
 */
static const gchar *const CONFINE_ETC_FILES[] = {
	"/etc/ld.so.cache", "/etc/ld.so.preload", "/etc/localtime",
	"/etc/gitattributes", "/etc/passwd", "/etc/group",
	"/etc/nsswitch.conf", NULL
};

typedef struct {
	guint64 handled_access_fs;
	guint64 handled_access_net;
	guint64 scoped;
} LlRulesetAttr;

/* The kernel's struct is packed: a u64 then an s32, 12 bytes. */
typedef struct __attribute__((packed)) {
	guint64 allowed_access;
	gint32  parent_fd;
} LlPathBeneathAttr;

struct _ClawtGitConfine {
	gint ruleset;
};

gint
clawt_git_confine_abi(void)
{
#if defined(SYS_landlock_create_ruleset)
	long abi;

	abi = syscall(SYS_landlock_create_ruleset, NULL, (gsize)0,
	              LL_CREATE_RULESET_VERSION);

	return abi > 0 ? (gint)abi : 0;
#else
	return 0;
#endif
}

/*
 * The ELF interpreter @program asks for (PT_INTERP), or NULL for a
 * static program.  The kernel opens it for execution as it starts
 * @program, so Landlock needs it allowed too.
 */
static gchar *
elf_interpreter(const gchar *program)
{
	guchar ident[EI_NIDENT];
	guint64 phoff = 0;
	guint phnum = 0;
	guint phentsize = 0;
	gboolean wide;
	gchar *contents = NULL;
	gint fd;
	guint i;

	fd = open(program, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return NULL;

	if (pread(fd, ident, sizeof(ident), 0) != (gssize)sizeof(ident) ||
	    memcmp(ident, ELFMAG, SELFMAG) != 0 ||
	    (ident[EI_CLASS] != ELFCLASS64 && ident[EI_CLASS] != ELFCLASS32)) {
		close(fd);
		return NULL;
	}

	wide = ident[EI_CLASS] == ELFCLASS64;

	/* The program headers' place, from the ELF header. */
	if (wide) {
		Elf64_Ehdr ehdr;

		if (pread(fd, &ehdr, sizeof(ehdr), 0) == (gssize)sizeof(ehdr)) {
			phoff = ehdr.e_phoff;
			phnum = ehdr.e_phnum;
			phentsize = ehdr.e_phentsize;
		}
	} else {
		Elf32_Ehdr ehdr;

		if (pread(fd, &ehdr, sizeof(ehdr), 0) == (gssize)sizeof(ehdr)) {
			phoff = ehdr.e_phoff;
			phnum = ehdr.e_phnum;
			phentsize = ehdr.e_phentsize;
		}
	}

	/* PT_INTERP's segment holds the interpreter's path, NUL-ended. */
	for (i = 0; i < phnum && i < 256 && contents == NULL; i++) {
		guint64 at = phoff + (guint64)i * phentsize;
		guint64 type = 0;
		guint64 offset = 0;
		guint64 size = 0;

		if (wide) {
			Elf64_Phdr phdr;

			if (pread(fd, &phdr, sizeof(phdr), (off_t)at) !=
			    (gssize)sizeof(phdr))
				break;
			type = phdr.p_type;
			offset = phdr.p_offset;
			size = phdr.p_filesz;
		} else {
			Elf32_Phdr phdr;

			if (pread(fd, &phdr, sizeof(phdr), (off_t)at) !=
			    (gssize)sizeof(phdr))
				break;
			type = phdr.p_type;
			offset = phdr.p_offset;
			size = phdr.p_filesz;
		}

		if (type == PT_INTERP && size > 1 && size < 4096) {
			gchar *path = g_malloc0((gsize)size + 1);

			if (pread(fd, path, (gsize)size, (off_t)offset) == (gssize)size)
				contents = path;
			else
				g_free(path);
		}
	}

	close(fd);

	return contents;
}

/*
 * One path-beneath rule.  A path that does not exist is skipped: there
 * is nothing there to reach.  Rights a file cannot have (READ_DIR and
 * the MAKE_ and REMOVE_ ones) are dropped for a file, as Landlock
 * requires.
 */
static gboolean
add_rule(gint ruleset, const gchar *path, guint64 access, guint64 handled,
         GError **error)
{
#if defined(SYS_landlock_add_rule)
	LlPathBeneathAttr attr;
	struct stat st;
	gint fd;

	fd = open(path, O_PATH | O_CLOEXEC);
	if (fd < 0)
		return TRUE;

	if (fstat(fd, &st) == 0 && !S_ISDIR(st.st_mode))
		access &= (LL_FS_EXECUTE | LL_FS_WRITE_FILE | LL_FS_READ_FILE |
		           LL_FS_TRUNCATE | LL_FS_IOCTL_DEV);

	memset(&attr, 0, sizeof(attr));
	attr.allowed_access = access & handled;
	attr.parent_fd = fd;

	if (attr.allowed_access != 0 &&
	    syscall(SYS_landlock_add_rule, ruleset, LL_RULE_PATH_BENEATH, &attr,
	            0) != 0) {
		gint saved = errno;

		close(fd);
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "cannot confine git to %s: %s", path,
		            g_strerror(saved));
		return FALSE;
	}

	close(fd);
	return TRUE;
#else
	(void)ruleset;
	(void)path;
	(void)access;
	(void)handled;
	(void)error;
	return TRUE;
#endif
}

ClawtGitConfine *
clawt_git_confine_new(
	const gchar * const *read_beneath,
	const gchar * const *write_beneath,
	GError             **error
){
#if defined(SYS_landlock_create_ruleset) && defined(SYS_landlock_add_rule)
	g_autofree gchar *git = NULL;
	g_autofree gchar *interpreter = NULL;
	LlRulesetAttr attr;
	ClawtGitConfine *self;
	guint64 write_rights;
	gsize attr_size;
	gint abi;
	gint ruleset;
	guint i;

	abi = clawt_git_confine_abi();

	if (abi < 1) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
		                    "this kernel has no Landlock (or it is off), "
		                    "so git cannot be confined");
		return NULL;
	}

#ifndef CONFINE_HAS_SECCOMP
	g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
	                    "built for an architecture with no socket filter, "
	                    "so git cannot be confined");
	return NULL;
#endif

	git = g_find_program_in_path("git");

	if (git == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		                    "git is not on PATH");
		return NULL;
	}

	interpreter = elf_interpreter(git);

	/*
	 * Every right this kernel knows is handled -- so denied unless a
	 * rule below grants it.  Network and scopes only where the ABI has
	 * them; the struct is cut to the size the ABI knows.  Reaching a
	 * pathname UNIX socket (ABI 9) is handled and granted nowhere; on an
	 * older kernel the seccomp filter is what keeps sockets out.
	 */
	memset(&attr, 0, sizeof(attr));
	attr.handled_access_fs = LL_FS_ABI1;
	if (abi >= 2)
		attr.handled_access_fs |= LL_FS_REFER;
	if (abi >= 3)
		attr.handled_access_fs |= LL_FS_TRUNCATE;
	if (abi >= 5)
		attr.handled_access_fs |= LL_FS_IOCTL_DEV;
	if (abi >= 9)
		attr.handled_access_fs |= LL_FS_RESOLVE_UNIX;
	attr_size = sizeof(guint64);
	if (abi >= 4) {
		attr.handled_access_net = LL_NET_BIND_TCP | LL_NET_CONNECT_TCP;
		attr_size = 2 * sizeof(guint64);
	}
	if (abi >= 6) {
		attr.scoped = LL_SCOPE_ABSTRACT_UNIX | LL_SCOPE_SIGNAL;
		attr_size = sizeof(attr);
	}

	ruleset = (gint)syscall(SYS_landlock_create_ruleset, &attr, attr_size,
	                        0);

	if (ruleset < 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
		            "cannot make a Landlock ruleset for git: %s",
		            g_strerror(errno));
		return NULL;
	}

	self = g_new0(ClawtGitConfine, 1);
	self->ruleset = ruleset;

	write_rights = attr.handled_access_fs &
	               ~(LL_FS_EXECUTE | LL_FS_READ_FILE | LL_FS_READ_DIR |
	                 LL_FS_RESOLVE_UNIX);

	/*
	 * Reading: the system (git, its libraries, its locale under /usr,
	 * the few /etc files of CONFINE_ETC_FILES), /dev/null, and what the
	 * caller names -- or all of it.  Executing: git and the interpreter
	 * that loads it.  The interpreter runs any ELF it can read, so
	 * "executes only git" is not a promise this makes: what holds is
	 * that whatever runs is under the same rules and has no socket.
	 */
	for (i = 0; CONFINE_ETC_FILES[i] != NULL; i++) {
		if (!add_rule(ruleset, CONFINE_ETC_FILES[i], LL_FS_READ_FILE,
		              attr.handled_access_fs, error)) {
			clawt_git_confine_free(self);
			return NULL;
		}
	}

	if (!add_rule(ruleset, "/usr", LL_FS_READ, attr.handled_access_fs,
	              error) ||
	    !add_rule(ruleset, "/dev/null", LL_FS_READ_FILE | LL_FS_WRITE_FILE,
	              attr.handled_access_fs, error) ||
	    !add_rule(ruleset, git, LL_FS_READ_FILE | LL_FS_EXECUTE,
	              attr.handled_access_fs, error) ||
	    (interpreter != NULL &&
	     !add_rule(ruleset, interpreter, LL_FS_READ_FILE | LL_FS_EXECUTE,
	               attr.handled_access_fs, error))) {
		clawt_git_confine_free(self);
		return NULL;
	}

	if (read_beneath == NULL) {
		if (!add_rule(ruleset, "/", LL_FS_READ, attr.handled_access_fs,
		              error)) {
			clawt_git_confine_free(self);
			return NULL;
		}
	}

	for (i = 0; read_beneath != NULL && read_beneath[i] != NULL; i++) {
		if (!g_path_is_absolute(read_beneath[i]))
			continue;
		if (!add_rule(ruleset, read_beneath[i], LL_FS_READ,
		              attr.handled_access_fs, error)) {
			clawt_git_confine_free(self);
			return NULL;
		}
	}

	for (i = 0; write_beneath != NULL && write_beneath[i] != NULL; i++) {
		if (!g_path_is_absolute(write_beneath[i]))
			continue;
		if (!add_rule(ruleset, write_beneath[i], LL_FS_READ | write_rights,
		              attr.handled_access_fs, error)) {
			clawt_git_confine_free(self);
			return NULL;
		}
	}

	return self;
#else
	(void)read_beneath;
	(void)write_beneath;
	g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
	                    "built without Landlock, so git cannot be confined");
	return NULL;
#endif
}

/*
 * Between fork and exec: async-signal-safe calls only.  no_new_privs is
 * what lets an unprivileged process restrict itself.  A child that
 * cannot be confined -- the Landlock ruleset or the seccomp filter
 * refused -- ends here rather than run git unconfined.
 */
static void
confine_child_setup(gpointer data)
{
	(void)data;

#if defined(SYS_landlock_restrict_self) && defined(CONFINE_HAS_SECCOMP)
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
	    syscall(SYS_landlock_restrict_self, CONFINE_CHILD_FD, 0) != 0 ||
	    prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &confine_program, 0, 0) !=
	        0)
		_exit(CONFINE_FAILED_STATUS);

	close(CONFINE_CHILD_FD);
#else
	_exit(CONFINE_FAILED_STATUS);
#endif
}

gboolean
clawt_git_confine_attach(
	ClawtGitConfine     *self,
	GSubprocessLauncher *launcher,
	GError             **error
){
	gint copy;

	g_return_val_if_fail(self != NULL, FALSE);
	g_return_val_if_fail(G_IS_SUBPROCESS_LAUNCHER(launcher), FALSE);

	/* The launcher takes the copy and closes it after the spawn. */
	copy = fcntl(self->ruleset, F_DUPFD_CLOEXEC, 0);

	if (copy < 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "cannot hand git its confinement: %s",
		            g_strerror(errno));
		return FALSE;
	}

	g_subprocess_launcher_take_fd(launcher, copy, CONFINE_CHILD_FD);
	g_subprocess_launcher_set_child_setup(launcher, confine_child_setup,
	                                      NULL, NULL);

	return TRUE;
}

void
clawt_git_confine_free(ClawtGitConfine *self)
{
	if (self == NULL)
		return;

	if (self->ruleset >= 0)
		close(self->ruleset);

	g_free(self);
}
