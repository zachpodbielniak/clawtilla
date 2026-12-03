/*
 * clawt-vnc-auth.h - The VNC password a virtual display's viewer needs
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Xvnc used to listen on 127.0.0.1 with `-SecurityTypes None`.  Loopback
 * is not a wall between agents: an agent's own box, with
 * `runtime.network: open`, shares the machine's network namespace, so
 * any agent could open any other agent's screen, watch it and type into
 * it (VENTURE #76).  Each start of an Xvnc display now makes a password
 * of its own, writes it where only the daemon looks, and asks for it
 * (`-SecurityTypes VncAuth`); the operator's viewer is handed it by the
 * daemon and nobody else is.
 *
 * VNC authentication is DES, with two oddities every implementation
 * shares: the key's bits are taken least significant first, and the
 * password file Xvnc reads is the password encrypted under a fixed,
 * published key.  The DES here is the plain FIPS 46-3 block cipher,
 * one block at a time -- enough for an 8-byte file and a 16-byte
 * challenge, and no new library for it.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib.h>
#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * CLAWT_VNC_PASSWORD_LENGTH:
 *
 * The characters in a generated VNC password.  VNC authentication reads
 * eight bytes of the password and ignores the rest, so eight is all a
 * longer one could ever be worth.
 */
#define CLAWT_VNC_PASSWORD_LENGTH (8)

/**
 * clawt_vnc_des_encrypt:
 * @key: (array fixed-size=8): the 64-bit key, standard bit order
 * @in: (array fixed-size=8): one block of plaintext
 * @out: (out caller-allocates) (array fixed-size=8): the ciphertext
 *
 * Encrypts one block with DES (FIPS 46-3), the key's parity bits
 * ignored.  Exposed for the known-answer tests; nothing outside VNC
 * authentication should use DES.
 */
void clawt_vnc_des_encrypt(const guint8 *key,
                           const guint8 *in,
                           guint8       *out);

/**
 * clawt_vnc_password_new:
 * @error: (out) (optional): return location for a #GError
 *
 * A fresh password from the kernel's random source: eight characters
 * from [A-Za-z0-9], about 47 bits.  Letters and digits only, so it
 * survives a `.vv` file and a viewer's password prompt alike.
 *
 * Returns: (transfer full) (nullable): the password, or %NULL with
 *   @error set when there was no randomness to be had
 */
gchar *clawt_vnc_password_new(GError **error);

/**
 * clawt_vnc_password_obfuscate:
 * @password: the password
 * @out: (out caller-allocates) (array fixed-size=8): the file's bytes
 *
 * What `vncpasswd -f` writes for @password: its first eight bytes,
 * padded with NULs, encrypted under VNC's fixed key.  This is the
 * format Xvnc's `-PasswordFile` reads.  It hides nothing from anybody
 * who can read the file -- the key is public -- which is why the file
 * is 0600 in a directory no box is given.
 */
void clawt_vnc_password_obfuscate(const gchar *password,
                                  guint8      *out);

/**
 * clawt_vnc_password_write:
 * @path: where to write the password file
 * @password: the password
 * @error: (out) (optional): return location for a #GError
 *
 * Writes @password as a `-PasswordFile`, mode 0600.  Whatever was at
 * @path is removed first and the file is created exclusively, not
 * through a symlink: the daemon is unconfined, and a link planted there
 * would have it write wherever the link pointed.
 *
 * Returns: %TRUE when the file was written
 */
gboolean clawt_vnc_password_write(const gchar  *path,
                                  const gchar  *password,
                                  GError      **error);

/**
 * clawt_vnc_password_save:
 * @path: where to keep the password
 * @password: the password
 * @error: (out) (optional): return location for a #GError
 *
 * Keeps @password itself, not obfuscated, in a private file (mode 0600,
 * created exclusively, never through a symlink) -- for a VM, whose VNC
 * server is libvirt's and outlives the daemon: a daemon started again
 * beside a running guest reads it back to hand the operator's viewer
 * (VENTURE #86).  Only somewhere no agent's box is given, as for the
 * Xvnc password file.
 *
 * Returns: %TRUE when the file was written
 */
gboolean clawt_vnc_password_save(const gchar  *path,
                                 const gchar  *password,
                                 GError      **error);

/**
 * clawt_vnc_password_load:
 * @path: a file clawt_vnc_password_save() wrote
 *
 * Reads a kept password back.  %NULL when there is no file, when @path
 * is a symlink, or when what is there is not a password
 * clawt_vnc_password_new() could have made.
 *
 * Returns: (transfer full) (nullable): the password
 */
gchar *clawt_vnc_password_load(const gchar *path);

/**
 * clawt_vnc_auth_response:
 * @password: the password
 * @challenge: (array fixed-size=16): the 16 bytes the server sent
 * @response: (out caller-allocates) (array fixed-size=16): the answer
 *
 * The client's half of VNC authentication (RFB security type 2): the
 * challenge encrypted with the password as the key, bits reversed.
 */
void clawt_vnc_auth_response(const gchar  *password,
                             const guint8 *challenge,
                             guint8       *response);

/**
 * clawt_vnc_parse_uri:
 * @uri: a `vnc://host:port` address
 * @host: (out) (transfer full) (optional): the host
 * @port: (out) (optional): the port
 *
 * Returns: %TRUE when @uri is a `vnc://` address with a host and a
 *   port between 1 and 65535
 */
gboolean clawt_vnc_parse_uri(const gchar  *uri,
                             gchar       **host,
                             guint        *port);

/**
 * clawt_vnc_viewer_file:
 * @host: the VNC server's host
 * @port: its port
 * @password: (nullable): the password, or %NULL for a server with none
 *
 * A `.vv` file for remote-viewer.  With a password it also says
 * `delete-this-file=1`, so remote-viewer removes it once read and the
 * password is not left in a downloads folder.
 *
 * Returns: (transfer full): the file's text
 */
gchar *clawt_vnc_viewer_file(const gchar *host,
                             guint        port,
                             const gchar *password);

/**
 * clawt_vnc_viewer_launch:
 * @uri: the viewer address, `vnc://host:port`
 * @password: (nullable): the server's password, or %NULL for none
 * @error: (out) (optional): return location for a #GError
 *
 * Opens @uri in remote-viewer.  Without a password the address is passed
 * as it is.  With one, the password never goes on a command line (any
 * process of the user's can read another's): it is written into a
 * `.vv` file, mode 0600, in a 0700 directory under the user's runtime
 * directory, and the file is removed when the viewer has read it or
 * exits, whichever comes first.
 *
 * Returns: %TRUE when the viewer was started
 */
gboolean clawt_vnc_viewer_launch(const gchar  *uri,
                                 const gchar  *password,
                                 GError      **error);

G_END_DECLS
