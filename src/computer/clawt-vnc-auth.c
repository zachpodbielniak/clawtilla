/*
 * clawt-vnc-auth.c - The VNC password a virtual display's viewer needs
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * See clawt-vnc-auth.h for why this exists.  Three pieces:
 *
 * - DES, one block, bit by bit from the FIPS 46-3 tables.  Slow by the
 *   standards of a cipher and irrelevant here: it runs once per display
 *   start and once per test.
 * - The two VNC conventions on top of it: the password file (the
 *   password under a fixed key) and the challenge response (the
 *   challenge under the password).  Both take the key's bits in reverse,
 *   the quirk of the original d3des every VNC server inherited.
 * - Handing the password to remote-viewer without a command line: a
 *   private `.vv` file, removed when the viewer is done with it.
 */

#include "clawtilla.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#if defined(__linux__)
#include <sys/random.h>
#endif

#include <glib/gstdio.h>

/* ── DES ─────────────────────────────────────────────────────────── */

/*
 * The standard's tables, 1-based bit numbers counted from the most
 * significant bit, exactly as printed in FIPS 46-3.
 */
static const guint8 des_ip[64] = {
	58, 50, 42, 34, 26, 18, 10,  2, 60, 52, 44, 36, 28, 20, 12,  4,
	62, 54, 46, 38, 30, 22, 14,  6, 64, 56, 48, 40, 32, 24, 16,  8,
	57, 49, 41, 33, 25, 17,  9,  1, 59, 51, 43, 35, 27, 19, 11,  3,
	61, 53, 45, 37, 29, 21, 13,  5, 63, 55, 47, 39, 31, 23, 15,  7
};

static const guint8 des_fp[64] = {
	40,  8, 48, 16, 56, 24, 64, 32, 39,  7, 47, 15, 55, 23, 63, 31,
	38,  6, 46, 14, 54, 22, 62, 30, 37,  5, 45, 13, 53, 21, 61, 29,
	36,  4, 44, 12, 52, 20, 60, 28, 35,  3, 43, 11, 51, 19, 59, 27,
	34,  2, 42, 10, 50, 18, 58, 26, 33,  1, 41,  9, 49, 17, 57, 25
};

static const guint8 des_e[48] = {
	32,  1,  2,  3,  4,  5,  4,  5,  6,  7,  8,  9,
	 8,  9, 10, 11, 12, 13, 12, 13, 14, 15, 16, 17,
	16, 17, 18, 19, 20, 21, 20, 21, 22, 23, 24, 25,
	24, 25, 26, 27, 28, 29, 28, 29, 30, 31, 32,  1
};

static const guint8 des_p[32] = {
	16,  7, 20, 21, 29, 12, 28, 17,  1, 15, 23, 26,  5, 18, 31, 10,
	 2,  8, 24, 14, 32, 27,  3,  9, 19, 13, 30,  6, 22, 11,  4, 25
};

static const guint8 des_pc1[56] = {
	57, 49, 41, 33, 25, 17,  9,  1, 58, 50, 42, 34, 26, 18,
	10,  2, 59, 51, 43, 35, 27, 19, 11,  3, 60, 52, 44, 36,
	63, 55, 47, 39, 31, 23, 15,  7, 62, 54, 46, 38, 30, 22,
	14,  6, 61, 53, 45, 37, 29, 21, 13,  5, 28, 20, 12,  4
};

static const guint8 des_pc2[48] = {
	14, 17, 11, 24,  1,  5,  3, 28, 15,  6, 21, 10,
	23, 19, 12,  4, 26,  8, 16,  7, 27, 20, 13,  2,
	41, 52, 31, 37, 47, 55, 30, 40, 51, 45, 33, 48,
	44, 49, 39, 56, 34, 53, 46, 42, 50, 36, 29, 32
};

static const guint8 des_shifts[16] = {
	1, 1, 2, 2, 2, 2, 2, 2, 1, 2, 2, 2, 2, 2, 2, 1
};

/* S1..S8: row (outer bits) by column (inner four bits). */
static const guint8 des_s[8][64] = {
	{ 14,  4, 13,  1,  2, 15, 11,  8,  3, 10,  6, 12,  5,  9,  0,  7,
	   0, 15,  7,  4, 14,  2, 13,  1, 10,  6, 12, 11,  9,  5,  3,  8,
	   4,  1, 14,  8, 13,  6,  2, 11, 15, 12,  9,  7,  3, 10,  5,  0,
	  15, 12,  8,  2,  4,  9,  1,  7,  5, 11,  3, 14, 10,  0,  6, 13 },
	{ 15,  1,  8, 14,  6, 11,  3,  4,  9,  7,  2, 13, 12,  0,  5, 10,
	   3, 13,  4,  7, 15,  2,  8, 14, 12,  0,  1, 10,  6,  9, 11,  5,
	   0, 14,  7, 11, 10,  4, 13,  1,  5,  8, 12,  6,  9,  3,  2, 15,
	  13,  8, 10,  1,  3, 15,  4,  2, 11,  6,  7, 12,  0,  5, 14,  9 },
	{ 10,  0,  9, 14,  6,  3, 15,  5,  1, 13, 12,  7, 11,  4,  2,  8,
	  13,  7,  0,  9,  3,  4,  6, 10,  2,  8,  5, 14, 12, 11, 15,  1,
	  13,  6,  4,  9,  8, 15,  3,  0, 11,  1,  2, 12,  5, 10, 14,  7,
	   1, 10, 13,  0,  6,  9,  8,  7,  4, 15, 14,  3, 11,  5,  2, 12 },
	{  7, 13, 14,  3,  0,  6,  9, 10,  1,  2,  8,  5, 11, 12,  4, 15,
	  13,  8, 11,  5,  6, 15,  0,  3,  4,  7,  2, 12,  1, 10, 14,  9,
	  10,  6,  9,  0, 12, 11,  7, 13, 15,  1,  3, 14,  5,  2,  8,  4,
	   3, 15,  0,  6, 10,  1, 13,  8,  9,  4,  5, 11, 12,  7,  2, 14 },
	{  2, 12,  4,  1,  7, 10, 11,  6,  8,  5,  3, 15, 13,  0, 14,  9,
	  14, 11,  2, 12,  4,  7, 13,  1,  5,  0, 15, 10,  3,  9,  8,  6,
	   4,  2,  1, 11, 10, 13,  7,  8, 15,  9, 12,  5,  6,  3,  0, 14,
	  11,  8, 12,  7,  1, 14,  2, 13,  6, 15,  0,  9, 10,  4,  5,  3 },
	{ 12,  1, 10, 15,  9,  2,  6,  8,  0, 13,  3,  4, 14,  7,  5, 11,
	  10, 15,  4,  2,  7, 12,  9,  5,  6,  1, 13, 14,  0, 11,  3,  8,
	   9, 14, 15,  5,  2,  8, 12,  3,  7,  0,  4, 10,  1, 13, 11,  6,
	   4,  3,  2, 12,  9,  5, 15, 10, 11, 14,  1,  7,  6,  0,  8, 13 },
	{  4, 11,  2, 14, 15,  0,  8, 13,  3, 12,  9,  7,  5, 10,  6,  1,
	  13,  0, 11,  7,  4,  9,  1, 10, 14,  3,  5, 12,  2, 15,  8,  6,
	   1,  4, 11, 13, 12,  3,  7, 14, 10, 15,  6,  8,  0,  5,  9,  2,
	   6, 11, 13,  8,  1,  4, 10,  7,  9,  5,  0, 15, 14,  2,  3, 12 },
	{ 13,  2,  8,  4,  6, 15, 11,  1, 10,  9,  3, 14,  5,  0, 12,  7,
	   1, 15, 13,  8, 10,  3,  7,  4, 12,  5,  6, 11,  0, 14,  9,  2,
	   7, 11,  4,  1,  9, 12, 14,  2,  0,  6, 10, 13, 15,  3,  5,  8,
	   2,  1, 14,  7,  4, 10,  8, 13, 15, 12,  9,  0,  3,  5,  6, 11 }
};

/*
 * Picks @count bits out of the @width-bit value @in, in the order the
 * table names them, into a value whose most significant bit is the
 * table's first entry.
 */
static guint64
des_permute(guint64 in, guint width, const guint8 *table, guint count)
{
	guint64 out;
	guint i;

	out = 0;
	for (i = 0; i < count; i++)
		out = (out << 1) | ((in >> (width - table[i])) & 1);
	return out;
}

/* A 28-bit half of the key schedule, rotated left by @by. */
static guint32
des_rotate28(guint32 half, guint by)
{
	return ((half << by) | (half >> (28 - by))) & 0x0fffffffu;
}

/* The round function: expand, mix in the subkey, substitute, permute. */
static guint32
des_f(guint32 right, guint64 subkey)
{
	guint64 x;
	guint32 out;
	guint i;

	x = des_permute(right, 32, des_e, 48) ^ subkey;
	out = 0;
	for (i = 0; i < 8; i++) {
		guint six = (guint)((x >> (42 - 6 * i)) & 0x3f);
		guint row = ((six & 0x20) >> 4) | (six & 1);
		guint col = (six >> 1) & 0x0f;

		out = (out << 4) | des_s[i][row * 16 + col];
	}
	return (guint32)des_permute(out, 32, des_p, 32);
}

void
clawt_vnc_des_encrypt(const guint8 *key, const guint8 *in, guint8 *out)
{
	guint64 k;
	guint64 block;
	guint64 cd;
	guint64 subkeys[16];
	guint32 c;
	guint32 d;
	guint32 left;
	guint32 right;
	guint i;

	g_return_if_fail(key != NULL && in != NULL && out != NULL);

	/* Bytes to integers, first byte most significant. */
	k = 0;
	block = 0;
	for (i = 0; i < 8; i++) {
		k = (k << 8) | key[i];
		block = (block << 8) | in[i];
	}

	/* The key schedule: PC-1, then sixteen rotations each through PC-2. */
	cd = des_permute(k, 64, des_pc1, 56);
	c = (guint32)(cd >> 28) & 0x0fffffffu;
	d = (guint32)cd & 0x0fffffffu;
	for (i = 0; i < 16; i++) {
		c = des_rotate28(c, des_shifts[i]);
		d = des_rotate28(d, des_shifts[i]);
		subkeys[i] = des_permute(((guint64)c << 28) | d, 56, des_pc2, 48);
	}

	/* Sixteen Feistel rounds between the initial and final permutations. */
	block = des_permute(block, 64, des_ip, 64);
	left = (guint32)(block >> 32);
	right = (guint32)block;
	for (i = 0; i < 16; i++) {
		guint32 next = left ^ des_f(right, subkeys[i]);

		left = right;
		right = next;
	}

	/* The halves swapped back before the final permutation. */
	block = des_permute(((guint64)right << 32) | left, 64, des_fp, 64);
	for (i = 0; i < 8; i++)
		out[i] = (guint8)(block >> (56 - 8 * i));

	/* Nothing of the key left on the stack beyond what must be. */
	memset(subkeys, 0, sizeof(subkeys));
}

/* ── VNC's conventions ───────────────────────────────────────────── */

/* The fixed key every VNC password file is encrypted under. */
static const guint8 vnc_file_key[8] = { 23, 82, 107, 6, 35, 78, 88, 7 };

/* One byte with its bits in the opposite order. */
static guint8
reverse_bits(guint8 byte)
{
	guint8 out;
	guint i;

	out = 0;
	for (i = 0; i < 8; i++)
		if (byte & (1u << i))
			out |= (guint8)(0x80u >> i);
	return out;
}

/*
 * A VNC key: eight bytes, each bit-reversed -- the original d3des took
 * key bits least significant first, and every VNC server since has had
 * to agree with it.
 */
static void
vnc_key(const guint8 *bytes, guint8 *key)
{
	guint i;

	for (i = 0; i < 8; i++)
		key[i] = reverse_bits(bytes[i]);
}

/* The first eight bytes of @password, NUL-padded. */
static void
password_block(const gchar *password, guint8 *block)
{
	gsize length;

	memset(block, 0, 8);
	length = (password != NULL) ? strlen(password) : 0;
	memcpy(block, password, MIN(length, (gsize)8));
}

/* Fills @buffer from the kernel's random source. */
static gboolean
random_bytes(guint8 *buffer, gsize length, GError **error)
{
	gsize got;

	got = 0;
#if defined(__linux__)
	while (got < length) {
		ssize_t n = getrandom(buffer + got, length - got, 0);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		got += (gsize)n;
	}
#endif
	if (got < length) {
		/* No getrandom: /dev/urandom says the same thing more slowly. */
		gint fd = g_open("/dev/urandom", O_RDONLY | O_CLOEXEC, 0);

		while (fd >= 0 && got < length) {
			ssize_t n = read(fd, buffer + got, length - got);

			if (n < 0 && errno == EINTR)
				continue;
			if (n <= 0)
				break;
			got += (gsize)n;
		}
		if (fd >= 0)
			close(fd);
	}
	if (got < length) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		                    "no random bytes for a VNC password: neither "
		                    "getrandom() nor /dev/urandom answered");
		return FALSE;
	}
	return TRUE;
}

gchar *
clawt_vnc_password_new(GError **error)
{
	static const gchar alphabet[] =
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
	gchar *password;
	guint8 pool[32];
	gsize have;
	gsize used;
	guint filled;

	password = g_malloc0(CLAWT_VNC_PASSWORD_LENGTH + 1);
	filled = 0;
	have = 0;
	used = 0;

	/*
	 * Rejection sampling: a byte of 248 or more is thrown away, so each
	 * of the 62 characters is equally likely (248 = 4 * 62).  The pool
	 * is refilled in the rare case 32 bytes did not give eight.
	 */
	while (filled < CLAWT_VNC_PASSWORD_LENGTH) {
		if (used == have) {
			if (!random_bytes(pool, sizeof(pool), error)) {
				g_free(password);
				return NULL;
			}
			have = sizeof(pool);
			used = 0;
		}
		if (pool[used] < 248)
			password[filled++] = alphabet[pool[used] % 62];
		used++;
	}

	memset(pool, 0, sizeof(pool));
	return password;
}

void
clawt_vnc_password_obfuscate(const gchar *password, guint8 *out)
{
	guint8 key[8];
	guint8 block[8];

	g_return_if_fail(password != NULL && out != NULL);

	vnc_key(vnc_file_key, key);
	password_block(password, block);
	clawt_vnc_des_encrypt(key, block, out);
	memset(block, 0, sizeof(block));
}

/*
 * Writes @len bytes to @path as a private file of the daemon's.
 *
 * Removed first and created exclusively: O_EXCL also refuses a symlink
 * at @path, dangling or not, so nothing an earlier occupant left there
 * decides where a password goes.  Shared by the Xvnc password file and
 * the VM's remembered password (VENTURE #86), which differ only in what
 * the bytes are.
 */
static gboolean
write_private(const gchar   *path,
              const guint8  *bytes,
              gsize          len,
              GError       **error)
{
	gint fd;
	gsize written;
	gint saved;

	if (g_unlink(path) != 0 && errno != ENOENT) {
		saved = errno;
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_RUNTIME_SPAWN,
		            "could not replace the VNC password file %s: %s", path,
		            g_strerror(saved));
		return FALSE;
	}

	fd = g_open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC |
	                      O_NOCTTY, 0600);
	if (fd < 0) {
		saved = errno;
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_RUNTIME_SPAWN,
		            "could not create the VNC password file %s: %s", path,
		            g_strerror(saved));
		return FALSE;
	}

	/* 0600 whatever the umask made of it. */
	if (fchmod(fd, 0600) != 0) {
		saved = errno;
		close(fd);
		g_unlink(path);
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_RUNTIME_SPAWN,
		            "could not make %s private: %s", path,
		            g_strerror(saved));
		return FALSE;
	}

	written = 0;
	while (written < len) {
		ssize_t n = write(fd, bytes + written, len - written);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		written += (gsize)n;
	}

	if (written < len || close(fd) != 0) {
		saved = errno;
		if (written < len)
			close(fd);
		g_unlink(path);
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_RUNTIME_SPAWN,
		            "could not write the VNC password file %s: %s", path,
		            g_strerror(saved));
		return FALSE;
	}
	return TRUE;
}

gboolean
clawt_vnc_password_write(const gchar  *path,
                         const gchar  *password,
                         GError      **error)
{
	guint8 bytes[8];
	gboolean ok;

	g_return_val_if_fail(path != NULL, FALSE);
	g_return_val_if_fail(password != NULL, FALSE);

	clawt_vnc_password_obfuscate(password, bytes);
	ok = write_private(path, bytes, sizeof(bytes), error);
	memset(bytes, 0, sizeof(bytes));
	return ok;
}

/*
 * Whether @text is a password clawt_vnc_password_new() could have made:
 * exactly CLAWT_VNC_PASSWORD_LENGTH letters and digits.
 */
static gboolean
password_is_wellformed(const gchar *text, gsize len)
{
	gsize i;

	if (len != CLAWT_VNC_PASSWORD_LENGTH)
		return FALSE;
	for (i = 0; i < len; i++) {
		if (!g_ascii_isalnum(text[i]))
			return FALSE;
	}
	return TRUE;
}

gboolean
clawt_vnc_password_save(const gchar  *path,
                        const gchar  *password,
                        GError      **error)
{
	g_return_val_if_fail(path != NULL, FALSE);
	g_return_val_if_fail(password != NULL, FALSE);

	return write_private(path, (const guint8 *)password, strlen(password),
	                     error);
}

gchar *
clawt_vnc_password_load(const gchar *path)
{
	gchar buf[CLAWT_VNC_PASSWORD_LENGTH + 2];
	gssize n;
	gint fd;

	g_return_val_if_fail(path != NULL, NULL);

	/*
	 * Not through a symlink, and nothing longer than a password: the file
	 * is the daemon's own, and anything else found there is not trusted
	 * to be one.
	 */
	fd = g_open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY, 0);
	if (fd < 0)
		return NULL;

	do {
		n = read(fd, buf, sizeof(buf));
	} while (n < 0 && errno == EINTR);
	close(fd);

	if (n < 0 || !password_is_wellformed(buf, (gsize)n)) {
		memset(buf, 0, sizeof(buf));
		return NULL;
	}

	{
		gchar *password = g_strndup(buf, (gsize)n);

		memset(buf, 0, sizeof(buf));
		return password;
	}
}

void
clawt_vnc_auth_response(const gchar  *password,
                        const guint8 *challenge,
                        guint8       *response)
{
	guint8 block[8];
	guint8 key[8];

	g_return_if_fail(password != NULL);
	g_return_if_fail(challenge != NULL && response != NULL);

	password_block(password, block);
	vnc_key(block, key);
	clawt_vnc_des_encrypt(key, challenge, response);
	clawt_vnc_des_encrypt(key, challenge + 8, response + 8);
	memset(block, 0, sizeof(block));
	memset(key, 0, sizeof(key));
}

/* ── The viewer ──────────────────────────────────────────────────── */

gboolean
clawt_vnc_parse_uri(const gchar *uri, gchar **host, guint *port)
{
	const gchar *rest;
	const gchar *colon;
	g_autofree gchar *name = NULL;
	guint64 number;
	gchar *end;

	if (uri == NULL || !g_str_has_prefix(uri, "vnc://"))
		return FALSE;

	rest = uri + strlen("vnc://");
	colon = strrchr(rest, ':');
	if (colon == NULL || colon == rest)
		return FALSE;

	end = NULL;
	number = g_ascii_strtoull(colon + 1, &end, 10);
	if (end == colon + 1 || (end != NULL && *end != '\0' && *end != '/') ||
	    number == 0 || number > 65535)
		return FALSE;

	name = g_strndup(rest, (gsize)(colon - rest));
	if (host != NULL)
		*host = g_steal_pointer(&name);
	if (port != NULL)
		*port = (guint)number;
	return TRUE;
}

gchar *
clawt_vnc_viewer_file(const gchar *host, guint port, const gchar *password)
{
	GString *out;

	g_return_val_if_fail(host != NULL, NULL);

	out = g_string_new("[virt-viewer]\ntype=vnc\n");
	g_string_append_printf(out, "host=%s\nport=%u\n", host, port);
	if (password != NULL) {
		g_string_append_printf(out, "password=%s\n", password);
		g_string_append(out, "delete-this-file=1\n");
	}
	return g_string_free(out, FALSE);
}

/* The viewer exited: its file goes, if it did not remove it itself. */
static void
on_viewer_exited(GObject *source, GAsyncResult *result, gpointer user_data)
{
	gchar *path = user_data;

	g_subprocess_wait_finish(G_SUBPROCESS(source), result, NULL);
	g_unlink(path);
	g_free(path);
}

/* A 0700 directory of the user's own for viewer files. */
static gchar *
viewer_dir(GError **error)
{
	g_autofree gchar *dir = g_build_filename(g_get_user_runtime_dir(),
	                                         "clawtilla-viewer", NULL);
	struct stat st;

	if (g_mkdir_with_parents(dir, 0700) != 0 ||
	    lstat(dir, &st) != 0 || !S_ISDIR(st.st_mode) ||
	    st.st_uid != getuid()) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		            "%s is not a private directory of this user's; the "
		            "viewer's password is not written there", dir);
		return NULL;
	}
	if ((st.st_mode & 0077) != 0 && g_chmod(dir, 0700) != 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		            "could not make %s private: %s", dir, g_strerror(errno));
		return NULL;
	}
	return g_steal_pointer(&dir);
}

gboolean
clawt_vnc_viewer_launch(const gchar *uri, const gchar *password,
                        GError **error)
{
	g_autofree gchar *binary = NULL;
	g_autofree gchar *host = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(GSubprocess) viewer = NULL;
	guint port;
	gint fd;
	gboolean wrote;

	g_return_val_if_fail(uri != NULL, FALSE);

	binary = g_find_program_in_path("remote-viewer");
	if (binary == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		                    "remote-viewer is not installed (Fedora: "
		                    "virt-viewer). The address is on the Screen "
		                    "tab.");
		return FALSE;
	}

	/* No password: the address is all the viewer needs. */
	if (password == NULL) {
		viewer = g_subprocess_new(G_SUBPROCESS_FLAGS_NONE, error, binary,
		                          uri, NULL);
		return viewer != NULL;
	}

	/* A password: into a private file, never onto a command line. */
	port = 0;
	if (!clawt_vnc_parse_uri(uri, &host, &port)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "'%s' is not a vnc://host:port address", uri);
		return FALSE;
	}
	dir = viewer_dir(error);
	if (dir == NULL)
		return FALSE;

	path = g_build_filename(dir, "viewer-XXXXXX.vv", NULL);
	fd = g_mkstemp_full(path, O_RDWR | O_CLOEXEC, 0600);
	if (fd < 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_RUNTIME_SPAWN,
		            "could not create a viewer file in %s: %s", dir,
		            g_strerror(errno));
		return FALSE;
	}
	text = clawt_vnc_viewer_file(host, port, password);
	wrote = (write(fd, text, strlen(text)) == (ssize_t)strlen(text));
	memset(text, 0, strlen(text));
	if (close(fd) != 0)
		wrote = FALSE;
	if (!wrote) {
		g_unlink(path);
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_RUNTIME_SPAWN,
		            "could not write the viewer file %s", path);
		return FALSE;
	}

	viewer = g_subprocess_new(G_SUBPROCESS_FLAGS_NONE, error, binary, path,
	                          NULL);
	if (viewer == NULL) {
		g_unlink(path);
		return FALSE;
	}

	/*
	 * remote-viewer removes the file once read (delete-this-file=1);
	 * this removes it on exit too, for a viewer that did not.
	 */
	g_subprocess_wait_async(viewer, NULL, on_viewer_exited,
	                        g_steal_pointer(&path));
	return TRUE;
}
