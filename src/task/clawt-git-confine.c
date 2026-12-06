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
 */

/* O_PATH. */
#define _GNU_SOURCE

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>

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
	 * them; the struct is cut to the size the ABI knows.
	 */
	memset(&attr, 0, sizeof(attr));
	attr.handled_access_fs = LL_FS_ABI1;
	if (abi >= 2)
		attr.handled_access_fs |= LL_FS_REFER;
	if (abi >= 3)
		attr.handled_access_fs |= LL_FS_TRUNCATE;
	if (abi >= 5)
		attr.handled_access_fs |= LL_FS_IOCTL_DEV;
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
	               ~(LL_FS_EXECUTE | LL_FS_READ_FILE | LL_FS_READ_DIR);

	/*
	 * Reading: the system (git, its libraries, its locale, ld.so.cache,
	 * /etc/passwd), /dev/null, and what the caller names -- or all of it.
	 * Executing: git and the interpreter that loads it, nothing else.
	 */
	if (!add_rule(ruleset, "/usr", LL_FS_READ, attr.handled_access_fs,
	              error) ||
	    !add_rule(ruleset, "/etc", LL_FS_READ, attr.handled_access_fs,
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
 * cannot be confined ends here rather than run git unconfined.
 */
static void
confine_child_setup(gpointer data)
{
	(void)data;

#if defined(SYS_landlock_restrict_self)
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
	    syscall(SYS_landlock_restrict_self, CONFINE_CHILD_FD, 0) != 0)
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
