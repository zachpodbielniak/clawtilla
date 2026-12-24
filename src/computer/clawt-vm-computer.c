/*
 * clawt-vm-computer.c - A virtual machine per agent
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

/* struct ucred, for whose qemu a socket is */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "clawtilla.h"
#include "computer/clawt-vm-computer.h"
#include "computer/clawt-observable.h"
#include "computer/clawt-screen.h"
#include "computer/clawt-vm-computer-private.h"
#include "computer/clawt-exec-output.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <glib/gstdio.h>


/*
 * How long a guest gets to act on a shutdown before it is powered off.
 * Long enough for a real system to stop its services, short enough that
 * stopping an agent is not something you go and make tea during.
 */
#define SHUTDOWN_GRACE_SECONDS (30)

/* How long a killed qemu gets to be gone. */
#define QEMU_KILL_SECONDS (5)

/*
 * Between the SIGTERM a command's deadline sends its ssh and the SIGKILL
 * after it: the ssh backend's figure, for the same reason -- a killed ssh
 * never closes its channel.
 */
#define VM_EXEC_TERM_GRACE_SECONDS (5)

/*
 * How long one command in the guest's graphical session may take: a
 * frame, a click, a file made ready.  Each is over in a second on a guest
 * that answers at all.
 */
#define VM_SESSION_TIMEOUT_SECONDS (30)

/* A frame comes back in base64, so more than an agent is ever shown. */
#define VM_SESSION_OUTPUT_BYTES (64 * 1024 * 1024)

/*
 * The emulator, matching the arch='x86_64' the domain asks for.  Both
 * backends name the same binary because they describe the same machine;
 * an aarch64 host wants a different one and does not have it yet.
 */
#define VM_EMULATOR_BINARY "qemu-system-x86_64"

struct _ClawtVmComputer {
    ClawtComputer parent_instance;

    ClawtVmBackend  backend;
    ClawtPodBridge *bridge;

    gchar *domain;
    gchar *uri;
    gchar *image;
    gchar *overlay;
    gchar *ssh_user;
    gchar *ssh_key;
    gchar *ssh_pubkey;
    gchar *ssh_host;
    gchar *seed_iso;
    gchar *uuid;

    /*
     * The QEMU binary the guest runs under, resolved once at
     * construction.  NULL means nothing found and each backend keeps
     * what it did before: no <emulator> element, and the bare name in
     * the qemu argv.
     */
    gchar *emulator;

    /* computer.vm.packages: installed at first boot, and only then. */
    GStrv  packages;

    /*
     * Whether the directory the compositor publishes frames into has
     * been made to belong to the account the compositor runs as, for
     * this boot of this guest.  Cleared when the machine starts, because
     * /tmp does not survive a reboot and neither does the answer.
     */
    gboolean frames_prepared;

    /*
     * Whether this boot has been offered the desktop update unit.
     * cloud-init reads its seed once, so a guest built before the unit
     * existed can only receive it over SSH -- once per boot is enough,
     * and the unit itself does the per-boot work from then on.
     */
    gboolean desktop_maintained;

    /*
     * The graphical session to build inside the guest, or NULL for a
     * headless VM -- which is every VM unless the agent was granted a
     * desktop.
     */
    ClawtGuestDesktop *desktop;

    guint    cpus;
    guint    memory_mb;
    guint    disk_gb;
    guint    width;
    guint    height;
    guint    ssh_port;

    /*
     * The host port forwarded to the guest's SSH.  Zero means nothing is
     * forwarded, which is the case when the address came from the config
     * and the user has their own route to the guest.
     */
    guint    forward_port;

    /*
     * TRUE when the config named the route (computer.vm.ssh_host), so
     * the recorded ssh-port file -- possibly left over from an era when
     * clawtilla owned the forwarding -- must never divert a dial.  When
     * this is FALSE the file is the record and ssh_port is a cache of
     * it, re-read before every dial by refresh_forwarded_port().
     */
    gboolean route_pinned;

    /* Seconds one command in the guest's session may take. */
    guint    session_timeout;

    gboolean snapshot_on_start;
    guint    snapshot_keep;
    gboolean cloud_init;

    gchar       *qmp_socket;

    /*
     * The VNC console's password and address (VENTURE #86).
     *
     * libvirt's VNC server listens on 127.0.0.1, and loopback is not a
     * wall between agents: a box with `runtime.network: open` shares the
     * host's network namespace.  So each start of the guest makes a
     * fresh password, libvirt asks for it, and only the operator's
     * computer.viewer is handed it.
     *
     * Behind a lock because the two sides run on different threads: the
     * agent's computer is started off the main context, the observer
     * asks for the address on its own thread, and the daemon reads both
     * on the main context when somebody opens a viewer.  vnc_uri is the
     * address the observer last read out of the running domain, NULL
     * when the domain was not running.
     */
    GMutex       vnc_lock;
    gchar       *vnc_password;
    gchar       *vnc_uri;

    /*
     * A test's stand-in for the vm_virtmanager module, or NULL for the
     * pod bridge.  Set only through clawt_vm_computer_test_set_libvirt().
     */
    ClawtVmLibvirtFunc libvirt_func;
    gpointer           libvirt_data;
};

static void vm_observable_init(ClawtObservableInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(
    ClawtVmComputer, clawt_vm_computer, CLAWT_TYPE_COMPUTER,
    G_IMPLEMENT_INTERFACE(CLAWT_TYPE_OBSERVABLE, vm_observable_init))

static gboolean libvirt_has_domain(ClawtVmComputer *self,
                                   gboolean        *out_known);
static gchar   *libvirt_domain_xml(ClawtVmComputer *self);
static gchar   *libvirt_domain_xml_full(ClawtVmComputer *self,
                                        gboolean         inactive);
static void     refresh_forwarded_port(ClawtVmComputer *self);
static GStrv    build_ssh_argv_as(ClawtVmComputer *self,
                                  const gchar     *login,
                                  const gchar     *command,
                                  guint            timeout_seconds,
                                  gboolean         interactive_stream);

ClawtComputer *
clawt_vm_computer_new(const gchar    *agent_id,
                      ClawtVmBackend  backend,
                      ClawtPodBridge *bridge)
{
    ClawtVmComputer *self = g_object_new(CLAWT_TYPE_VM_COMPUTER, NULL);

    self->backend = backend;

    if (bridge != NULL)
        self->bridge = g_object_ref(bridge);

    self->domain = g_strdup_printf("clawt-%s",
                                   agent_id != NULL ? agent_id : "agent");

    /*
     * Resolved here rather than at provision time so the ordinary path
     * and the tested path are the same one.  A test that wants no
     * emulator clears it; the factory overrides it from the config.
     */
    self->emulator = clawt_vm_emulator_path(VM_EMULATOR_BINARY, NULL);

    clawt_computer_bind_agent(CLAWT_COMPUTER(self), agent_id);

    return CLAWT_COMPUTER(self);
}

/*
 * Where a distribution puts its emulator.  One entry, because
 * /usr/bin is where Fedora, Enterprise Linux, Debian, Ubuntu and Arch
 * all put a binary by this name -- and a root nothing has ever been
 * found in is a claim rather than a fallback.  Enterprise Linux's
 * /usr/libexec/qemu-kvm is a different *name*, so listing that
 * directory would not reach it either; a host whose QEMU is somewhere
 * else names it with computer.vm.emulator.
 */
static const gchar *const default_emulator_roots[] = {
    "/usr/bin",
    NULL
};

gchar *
clawt_vm_emulator_path(const gchar *binary, const gchar * const *roots)
{
    guint i;

    g_return_val_if_fail(binary != NULL, NULL);

    if (roots == NULL)
        roots = default_emulator_roots;

    for (i = 0; roots[i] != NULL; i++) {
        g_autofree gchar *candidate =
            g_build_filename(roots[i], binary, NULL);

        if (g_file_test(candidate, G_FILE_TEST_IS_EXECUTABLE))
            return g_steal_pointer(&candidate);
    }

    /*
     * PATH last.  A host that keeps QEMU somewhere else -- a Nix store,
     * a home-built one -- still works; it simply does not win over the
     * distribution's copy on a host that has both.
     */
    return g_find_program_in_path(binary);
}

#define SETTER(name, field)                                            \
    void                                                               \
    clawt_vm_computer_set_##name(ClawtVmComputer *self,                \
                                 const gchar     *value)               \
    {                                                                  \
        g_return_if_fail(CLAWT_IS_VM_COMPUTER(self));                  \
        if (value == NULL)                                             \
            return;                                                    \
        g_free(self->field);                                           \
        self->field = g_strdup(value);                                 \
    }

SETTER(domain, domain)
SETTER(uri, uri)
SETTER(image, image)

#undef SETTER

/*
 * Hand-written rather than another SETTER, because that macro treats
 * NULL as "leave it alone" and here NULL is a real answer: it is how a
 * host with no QEMU at all, and a test asserting that case, say there is
 * no emulator to name.
 */
void
clawt_vm_computer_set_emulator(ClawtVmComputer *self, const gchar *emulator)
{
    g_return_if_fail(CLAWT_IS_VM_COMPUTER(self));

    g_free(self->emulator);
    self->emulator = g_strdup(emulator);
}

const gchar *
clawt_vm_computer_get_emulator(ClawtVmComputer *self)
{
    g_return_val_if_fail(CLAWT_IS_VM_COMPUTER(self), NULL);

    return self->emulator;
}

void
clawt_vm_computer_set_packages(ClawtVmComputer     *self,
                               const gchar * const *packages)
{
    g_return_if_fail(CLAWT_IS_VM_COMPUTER(self));

    g_strfreev(self->packages);
    self->packages = g_strdupv((GStrv)packages);
}

void
clawt_vm_computer_set_resources(ClawtVmComputer *self,
                                guint            cpus,
                                guint            memory_mb,
                                guint            disk_gb)
{
    g_return_if_fail(CLAWT_IS_VM_COMPUTER(self));

    if (cpus > 0)
        self->cpus = cpus;
    if (memory_mb > 0)
        self->memory_mb = memory_mb;
    if (disk_gb > 0)
        self->disk_gb = disk_gb;
}

gboolean
clawt_vm_computer_parse_resolution(const gchar *text,
                                   guint       *width,
                                   guint       *height)
{
    guint64 w;
    guint64 h;
    const gchar *x;
    gchar *end = NULL;

    if (text == NULL || *text == '\0')
        return FALSE;

    /*
     * Either separator, because both get typed and neither is wrong in
     * any way worth refusing somebody over.
     */
    x = strpbrk(text, "xX*");

    if (x == NULL || x == text || x[1] == '\0')
        return FALSE;

    w = g_ascii_strtoull(text, &end, 10);

    if (end != x)
        return FALSE;

    h = g_ascii_strtoull(x + 1, &end, 10);

    if (end == NULL || *end != '\0')
        return FALSE;

    /*
     * Bounded at both ends.  Zero is not a screen, and a number large
     * enough to overflow the framebuffer arithmetic would be refused by
     * the hypervisor a long way from the line that caused it.
     */
    if (w < 640 || h < 480 || w > 16384 || h > 16384)
        return FALSE;

    if (width != NULL)
        *width = (guint)w;
    if (height != NULL)
        *height = (guint)h;

    return TRUE;
}

void
clawt_vm_computer_set_resolution(ClawtVmComputer *self,
                                 const gchar     *resolution)
{
    guint w = 0;
    guint h = 0;

    g_return_if_fail(CLAWT_IS_VM_COMPUTER(self));

    /*
     * A bad value leaves the hypervisor's own default rather than
     * emitting nonsense into a domain.  It is refused at config
     * validation, so reaching here with one means somebody bypassed
     * that, and a VM with a screen is better than no VM at all.
     */
    if (!clawt_vm_computer_parse_resolution(resolution, &w, &h))
        return;

    self->width = w;
    self->height = h;
}

void
clawt_vm_computer_set_ssh(ClawtVmComputer *self,
                          const gchar     *user,
                          const gchar     *key_path,
                          const gchar     *host,
                          guint            port)
{
    g_return_if_fail(CLAWT_IS_VM_COMPUTER(self));

    if (user != NULL) {
        g_free(self->ssh_user);
        self->ssh_user = g_strdup(user);
    }

    if (key_path != NULL) {
        g_free(self->ssh_key);
        self->ssh_key = clawt_expand_path(key_path);
    }

    if (host != NULL) {
        g_free(self->ssh_host);
        self->ssh_host = g_strdup(host);

        /*
         * An address in the config is the user's own route to the
         * guest, so the recorded forward -- if one was ever written --
         * stops being the record.  Only the host pins: the schema says
         * ssh_port is ignored while clawtilla forwards a port of its
         * own choosing, and every agent gets the default 22 through
         * this same call.
         */
        self->route_pinned = TRUE;
    }

    if (port > 0)
        self->ssh_port = port;
}

void
clawt_vm_computer_set_desktop(ClawtVmComputer   *self,
                              ClawtGuestDesktop *desktop)
{
    g_return_if_fail(CLAWT_IS_VM_COMPUTER(self));

    g_clear_pointer(&self->desktop, clawt_guest_desktop_unref);

    if (desktop != NULL)
        self->desktop = clawt_guest_desktop_ref(desktop);
}

ClawtGuestDesktop *
clawt_vm_computer_get_desktop(ClawtVmComputer *self)
{
    g_return_val_if_fail(CLAWT_IS_VM_COMPUTER(self), NULL);

    return self->desktop;
}

void
clawt_vm_computer_set_cloud_init(ClawtVmComputer *self, gboolean enabled)
{
    g_return_if_fail(CLAWT_IS_VM_COMPUTER(self));

    self->cloud_init = enabled;
}

void
clawt_vm_computer_set_port_forward(ClawtVmComputer *self, guint host_port)
{
    g_return_if_fail(CLAWT_IS_VM_COMPUTER(self));

    self->forward_port = host_port;
}

const gchar *
clawt_vm_computer_get_ssh_host(ClawtVmComputer *self)
{
    g_return_val_if_fail(CLAWT_IS_VM_COMPUTER(self), NULL);

    return self->ssh_host;
}

guint
clawt_vm_computer_get_ssh_port(ClawtVmComputer *self)
{
    g_return_val_if_fail(CLAWT_IS_VM_COMPUTER(self), 0);

    /*
     * Re-read here as well as before a dial, so whatever reports the
     * port -- computer.status, a client's inspector -- names the one
     * that will actually be dialled rather than the one this object
     * happened to learn first.
     */
    refresh_forwarded_port(self);

    return self->ssh_port;
}

void
clawt_vm_computer_set_uuid(ClawtVmComputer *self, const gchar *uuid)
{
    g_return_if_fail(CLAWT_IS_VM_COMPUTER(self));

    g_free(self->uuid);
    self->uuid = g_strdup(uuid);
}

void
clawt_vm_computer_set_seed_iso(ClawtVmComputer *self, const gchar *path)
{
    g_return_if_fail(CLAWT_IS_VM_COMPUTER(self));

    g_free(self->seed_iso);
    self->seed_iso = g_strdup(path);
}

void
clawt_vm_computer_set_snapshot_on_start(ClawtVmComputer *self,
                                        gboolean         snapshot)
{
    g_return_if_fail(CLAWT_IS_VM_COMPUTER(self));

    self->snapshot_on_start = snapshot;
}

void
clawt_vm_computer_set_snapshot_keep(ClawtVmComputer *self,
                                    guint            keep)
{
    g_return_if_fail(CLAWT_IS_VM_COMPUTER(self));

    self->snapshot_keep = keep;
}

ClawtVmBackend
clawt_vm_computer_get_backend(ClawtVmComputer *self)
{
    g_return_val_if_fail(CLAWT_IS_VM_COMPUTER(self), CLAWT_VM_BACKEND_LIBVIRT);

    return self->backend;
}

/* ── Domain XML ──────────────────────────────────────────────────── */

/*
 * A UUID derived from the domain's name, so it is the same every time.
 *
 * Without one libvirt invents a fresh UUID on each define and then
 * refuses the name it already holds -- "domain 'clawt-x' already exists
 * with uuid ..." -- so provisioning worked exactly once and every later
 * start of the same agent failed. Naming the UUID makes define a
 * redefine, which is what it was always meant to be.
 *
 * Built like a version 5 UUID: SHA-1 of the name, with the version and
 * variant bits set so libvirt accepts it as well formed.
 */
static gchar *
stable_uuid(const gchar *name)
{
    g_autofree gchar *digest = NULL;
    gchar hex[33];

    digest = g_compute_checksum_for_string(G_CHECKSUM_SHA1, name, -1);

    memcpy(hex, digest, 32);
    hex[32] = '\0';

    hex[12] = '5';
    hex[16] = '8';

    return g_strdup_printf("%.8s-%.4s-%.4s-%.4s-%.12s",
                           hex, hex + 8, hex + 12, hex + 16, hex + 20);
}

/* ── The VNC console (VENTURE #86) ──────────────────────────────── */

/*
 * Overwrites a secret before it is freed, so a password does not
 * outlive its use in freed heap any longer than it has to.
 */
static void
wipe_secret(gchar **secret)
{
    if (*secret != NULL)
        memset(*secret, 0, strlen(*secret));
    g_clear_pointer(secret, g_free);
}

/*
 * The value of attribute @name in the tag running from @tag to @end, or
 * NULL.  Matched only at an attribute boundary, so `port` is not found
 * inside `autoport`, and with either quote, because libvirt writes
 * single quotes and a hand-written definition may not.
 */
static gchar *
tag_attr(const gchar *tag, const gchar *end, const gchar *name)
{
    gsize len = strlen(name);
    const gchar *p;

    for (p = tag; p + len + 2 < end; p++) {
        const gchar *value;
        const gchar *close;
        gchar quote;

        if (!g_ascii_isspace(p[0]) || strncmp(p + 1, name, len) != 0 ||
            p[1 + len] != '=')
            continue;

        quote = p[2 + len];

        if (quote != '\'' && quote != '"')
            continue;

        value = p + 3 + len;
        close = memchr(value, quote, (gsize)(end - value));

        if (close == NULL)
            return NULL;

        return g_strndup(value, (gsize)(close - value));
    }

    return NULL;
}

/*
 * The first <graphics> element of type vnc in @xml: its start, and the
 * '>' that closes its opening tag in *@end.  Attribute values in XML
 * libvirt wrote cannot hold a bare '>', so the first one ends the tag.
 */
static const gchar *
vnc_graphics_tag(const gchar *xml, const gchar **end)
{
    const gchar *tag = xml;

    while ((tag = strstr(tag, "<graphics")) != NULL) {
        const gchar *close = strchr(tag, '>');
        g_autofree gchar *type = NULL;

        if (close == NULL)
            return NULL;

        type = tag_attr(tag, close, "type");

        if (g_strcmp0(type, "vnc") == 0) {
            *end = close;
            return tag;
        }

        tag = close;
    }

    return NULL;
}

gchar *
clawt_vm_domain_xml_vnc_uri(const gchar *xml)
{
    const gchar *tag;
    const gchar *end = NULL;
    g_autofree gchar *port_text = NULL;
    g_autofree gchar *listen = NULL;
    gint64 port;

    g_return_val_if_fail(xml != NULL, NULL);

    tag = vnc_graphics_tag(xml, &end);

    if (tag == NULL)
        return NULL;

    port_text = tag_attr(tag, end, "port");

    if (port_text == NULL)
        return NULL;

    port = g_ascii_strtoll(port_text, NULL, 10);

    /*
     * -1 is libvirt saying "not allocated", which is what a defined but
     * stopped domain reports.  Not a failure, and not something to
     * report as one: the VM is simply off.
     */
    if (port <= 0 || port > 65535)
        return NULL;

    listen = tag_attr(tag, end, "listen");

    return g_strdup_printf("vnc://%s:%" G_GINT64_FORMAT,
                           (listen != NULL && *listen != '\0')
                           ? listen : "127.0.0.1", port);
}

gchar *
clawt_vm_domain_xml_set_vnc_password(const gchar *xml,
                                     const gchar *password)
{
    const gchar *tag;
    const gchar *end = NULL;
    const gchar *p;
    g_autoptr(GString) out = NULL;

    g_return_val_if_fail(xml != NULL, NULL);
    g_return_val_if_fail(password != NULL, NULL);

    tag = vnc_graphics_tag(xml, &end);

    if (tag == NULL)
        return NULL;

    out = g_string_new_len(xml, (gssize)(tag - xml));
    g_string_append(out, "<graphics");

    /*
     * Copied attribute by attribute, dropping any passwd already there.
     * libvirt hides the password from a dump unless asked for secure
     * information, so the usual input has none -- but a definition that
     * does carry one must not end up with two.
     */
    p = tag + strlen("<graphics");

    while (p < end) {
        const gchar *attr = p;
        const gchar *eq;
        gchar quote;
        const gchar *close;

        while (attr < end && g_ascii_isspace(*attr))
            attr++;

        eq = memchr(attr, '=', (gsize)(end - attr));

        if (attr >= end || *attr == '/' || eq == NULL || eq + 1 >= end) {
            g_string_append_len(out, p, (gssize)(end - p));
            break;
        }

        quote = eq[1];
        close = (quote == '\'' || quote == '"')
                ? memchr(eq + 2, quote, (gsize)(end - (eq + 2))) : NULL;

        if (close == NULL) {
            g_string_append_len(out, p, (gssize)(end - p));
            break;
        }

        if (!((gsize)(eq - attr) == strlen("passwd") &&
              strncmp(attr, "passwd", strlen("passwd")) == 0))
            g_string_append_len(out, p, (gssize)(close + 1 - p));

        p = close + 1;
    }

    /*
     * Before a self-closing slash, so `<graphics .../>` stays one.
     */
    if (out->len > 0 && out->str[out->len - 1] == '/') {
        g_string_truncate(out, out->len - 1);
        g_string_append_printf(out, " passwd='%s'/", password);
    } else {
        g_string_append_printf(out, " passwd='%s'", password);
    }

    g_string_append(out, end);

    return g_string_free(g_steal_pointer(&out), FALSE);
}

/*
 * The password the next domain XML carries, made now if there is none
 * yet.  Every rendered definition has one: a VNC server defined without
 * a password is the hole this closes, and a definition that is only
 * ever replaced at start is still a definition somebody can start by
 * hand in virt-manager.
 */
static gchar *
vnc_password_ensure(ClawtVmComputer *self)
{
    g_autoptr(GMutexLocker) locker = g_mutex_locker_new(&self->vnc_lock);
    g_autoptr(GError) error = NULL;

    if (self->vnc_password == NULL)
        self->vnc_password = clawt_vnc_password_new(&error);

    if (self->vnc_password == NULL)
        g_warning("vm %s: no VNC password could be made (%s); the domain "
                  "is defined without a VNC console", self->domain,
                  error != NULL ? error->message : "no randomness");

    return g_strdup(self->vnc_password);
}

/*
 * Where the password of the running guest is kept, beside the overlay
 * and the generated SSH key: a daemon started again finds the guest
 * running, and the VNC server still wants the password it was started
 * with.  The directory is 0700 and no agent's box is given it.
 */
static gchar *
vnc_password_path(ClawtVmComputer *self)
{
    const gchar *agent_id = clawt_computer_get_agent_id(CLAWT_COMPUTER(self));

    return g_build_filename(g_get_user_data_dir(), "clawtilla", "vms",
                            agent_id != NULL ? agent_id : "agent",
                            "vnc-password", NULL);
}

gchar *
clawt_vm_computer_prepare_vnc(ClawtVmComputer  *self,
                              const gchar      *xml,
                              gchar           **password,
                              GError          **error)
{
    g_autofree gchar *fresh = NULL;
    gchar *passworded;

    g_return_val_if_fail(CLAWT_IS_VM_COMPUTER(self), NULL);
    g_return_val_if_fail(xml != NULL, NULL);
    g_return_val_if_fail(password != NULL, NULL);

    *password = NULL;

    fresh = clawt_vnc_password_new(error);

    if (fresh == NULL)
        return NULL;

    passworded = clawt_vm_domain_xml_set_vnc_password(xml, fresh);

    /*
     * A domain somebody edited to have no VNC console has nothing to
     * protect and nothing to hand a viewer: defined as it is.
     */
    if (passworded == NULL) {
        wipe_secret(&fresh);
        return g_strdup(xml);
    }

    *password = g_steal_pointer(&fresh);

    return passworded;
}

/*
 * Where a password waits between being written into the definition and
 * the guest really being created with it.  Beside the kept one, so the
 * rename that commits it stays on one filesystem.
 */
static gchar *
vnc_password_staged_path(ClawtVmComputer *self)
{
    g_autofree gchar *path = vnc_password_path(self);

    return g_strconcat(path, ".new", NULL);
}

/*
 * Writes @password where it waits for the start to succeed.  Done before
 * anything is asked of libvirt, so a disk that cannot take the file
 * refuses the start while the guest and the kept password are untouched.
 */
static gboolean
vnc_stage(ClawtVmComputer  *self,
          const gchar      *password,
          GError          **error)
{
    g_autofree gchar *staged = vnc_password_staged_path(self);
    g_autofree gchar *dir = g_path_get_dirname(staged);

    return clawt_ensure_dir(dir, 0700, error) &&
           clawt_vnc_password_save(staged, password, error);
}

/* A start that failed: the staged password never reached a guest. */
static void
vnc_unstage(ClawtVmComputer *self)
{
    g_autofree gchar *staged = vnc_password_staged_path(self);

    if (g_unlink(staged) != 0 && errno != ENOENT)
        g_warning("vm %s: could not remove %s: %s", self->domain, staged,
                  g_strerror(errno));
}

/*
 * The guest was created with @password, so it is the one kept and the
 * one handed out.  @password %NULL is a guest with no VNC console: there
 * is nothing to hand out, and nothing kept for it either.
 *
 * Memory is set even when the rename fails -- it is what the live VNC
 * server wants, and the viewer is asked for it now; only a daemon
 * restarted beside this guest would then read the older file, and the
 * warning says so.
 */
static void
vnc_commit(ClawtVmComputer  *self,
           gchar           **password)
{
    g_autofree gchar *path = vnc_password_path(self);
    g_autofree gchar *staged = vnc_password_staged_path(self);
    g_autoptr(GMutexLocker) locker = NULL;

    if (*password != NULL) {
        if (g_rename(staged, path) != 0)
            g_warning("vm %s: the console's password could not be kept in "
                      "%s (%s); a daemon restarted beside this guest will "
                      "not know it", self->domain, path, g_strerror(errno));
    } else if (g_unlink(path) != 0 && errno != ENOENT) {
        g_warning("vm %s: could not remove %s: %s", self->domain, path,
                  g_strerror(errno));
    }

    locker = g_mutex_locker_new(&self->vnc_lock);
    wipe_secret(&self->vnc_password);
    self->vnc_password = g_steal_pointer(password);
}

/*
 * A guest found already running -- the daemon was restarted beside it --
 * keeps the password it was started with, which is the one kept on disk.
 * A guest started before VENTURE #86 has none, and its console stays as
 * open as it was until the agent is stopped and started again.
 */
static void
vnc_adopt(ClawtVmComputer *self)
{
    g_autofree gchar *path = vnc_password_path(self);
    gchar *password = clawt_vnc_password_load(path);
    g_autoptr(GMutexLocker) locker = g_mutex_locker_new(&self->vnc_lock);

    wipe_secret(&self->vnc_password);
    self->vnc_password = password;

    if (password == NULL)
        g_message("vm %s: running with no VNC password clawtilla knows; "
                  "stop and start the agent to give its console one",
                  self->domain);
}

/*
 * Drops the remembered viewer address.  libvirt picks the port at each
 * start, so an address kept across a stop or a start names last boot's
 * port -- and computer.viewer would hand it out, with this boot's
 * password, for a guest that is off or listening somewhere else.
 */
static void
vnc_forget_uri(ClawtVmComputer *self)
{
    g_autoptr(GMutexLocker) locker = g_mutex_locker_new(&self->vnc_lock);

    g_clear_pointer(&self->vnc_uri, g_free);
}

gchar *
clawt_vm_computer_dup_vnc_password(ClawtVmComputer *self)
{
    g_autoptr(GMutexLocker) locker = NULL;

    g_return_val_if_fail(CLAWT_IS_VM_COMPUTER(self), NULL);

    locker = g_mutex_locker_new(&self->vnc_lock);

    return g_strdup(self->vnc_password);
}

gchar *
clawt_vm_computer_dup_viewer_uri(ClawtVmComputer *self)
{
    g_autoptr(GMutexLocker) locker = NULL;

    g_return_val_if_fail(CLAWT_IS_VM_COMPUTER(self), NULL);

    locker = g_mutex_locker_new(&self->vnc_lock);

    return g_strdup(self->vnc_uri);
}

void
clawt_vm_computer_test_set_session_timeout(ClawtVmComputer *self,
                                           guint            seconds)
{
    g_return_if_fail(CLAWT_IS_VM_COMPUTER(self));

    self->session_timeout = seconds;
}

void
clawt_vm_computer_test_set_viewer(ClawtVmComputer *self,
                                  const gchar     *uri,
                                  const gchar     *password)
{
    g_autoptr(GMutexLocker) locker = NULL;

    g_return_if_fail(CLAWT_IS_VM_COMPUTER(self));

    locker = g_mutex_locker_new(&self->vnc_lock);

    g_free(self->vnc_uri);
    self->vnc_uri = g_strdup(uri);
    wipe_secret(&self->vnc_password);
    self->vnc_password = g_strdup(password);
}

void
clawt_vm_computer_test_set_libvirt(ClawtVmComputer    *self,
                                   ClawtVmLibvirtFunc  func,
                                   gpointer            user_data)
{
    g_return_if_fail(CLAWT_IS_VM_COMPUTER(self));

    self->libvirt_func = func;
    self->libvirt_data = user_data;
}

gchar *
clawt_vm_computer_build_domain_xml(ClawtVmComputer *self)
{
    g_autoptr(GString) out = NULL;
    g_autofree gchar *escaped_domain = NULL;
    GPtrArray *mounts;
    guint i;

    g_return_val_if_fail(CLAWT_IS_VM_COMPUTER(self), NULL);

    out = g_string_new(NULL);
    escaped_domain = g_markup_escape_text(self->domain, -1);
    mounts = clawt_computer_get_mounts(CLAWT_COMPUTER(self));

    g_string_append(out, "<domain type='kvm'>\n");
    g_string_append_printf(out, "  <name>%s</name>\n", escaped_domain);

    {
        /*
         * A domain libvirt already knows keeps the UUID it already has;
         * only a new one gets the derived value.
         */
        g_autofree gchar *derived = NULL;
        const gchar *uuid = self->uuid;

        if (uuid == NULL) {
            derived = stable_uuid(self->domain);
            uuid = derived;
        }

        g_string_append_printf(out, "  <uuid>%s</uuid>\n", uuid);
    }

    g_string_append_printf(out, "  <memory unit='MiB'>%u</memory>\n",
                           self->memory_mb);
    g_string_append_printf(out, "  <vcpu>%u</vcpu>\n", self->cpus);

    /*
     * The host's own CPU, because naming none is not neutral.
     *
     * libvirt fills in a default when the domain says nothing, and that
     * default is `qemu64` -- an x86-64-v1 model from 2003 with no SSE4.2
     * and no AVX. Every distribution in the catalog booted on it except
     * one: RHEL 10 raised its baseline to **x86-64-v3**, so a CentOS
     * Stream 10 guest stops in the kernel before it has initialised
     * anything.
     *
     * What that looks like from outside is a VM that is definitely
     * running, a console reading "Display output is not active", and ssh
     * answering `kex_exchange_identification: Connection reset by peer`
     * -- the same three symptoms as a VM with no disk at all, and
     * nothing anywhere naming a CPU.
     *
     * host-passthrough rather than a named model: the domain is already
     * type='kvm', so the host CPU is available by definition, and
     * picking a model would be picking a baseline to be wrong about
     * again the next time somebody raises theirs.
     */
    g_string_append(out,
        "  <cpu mode='host-passthrough' check='none' migratable='on'/>\n");

    /*
     * virtiofs needs shared memory backing, and libvirt rejects the device
     * without it.  Emitted whenever there is a mount at all, since the
     * failure is otherwise a rejected domain definition whose message does
     * not obviously point here.
     */
    if (mounts != NULL && mounts->len > 0) {
        g_string_append(out,
            "  <memoryBacking>\n"
            "    <source type='memfd'/>\n"
            "    <access mode='shared'/>\n"
            "  </memoryBacking>\n");
    }

    g_string_append(out,
        "  <os>\n"
        "    <type arch='x86_64' machine='q35'>hvm</type>\n"
        "    <boot dev='hd'/>\n"
        "  </os>\n"
        "  <features><acpi/><apic/></features>\n"
        "  <devices>\n");

    /*
     * Named, never left to libvirt.  Left out, libvirt picks one by
     * searching the session daemon's own PATH -- so a host with another
     * package manager ahead of /usr/bin gets a domain pointing into a
     * home directory, which SELinux refuses to let svirt_t start.  The
     * domain defines and the guest never runs.
     */
    if (self->emulator != NULL) {
        g_autofree gchar *escaped_emulator =
            g_markup_escape_text(self->emulator, -1);

        g_string_append_printf(out, "    <emulator>%s</emulator>\n",
                               escaped_emulator);
    }

    if (self->overlay != NULL || self->image != NULL) {
        g_autofree gchar *disk = g_markup_escape_text(
            self->overlay != NULL ? self->overlay : self->image, -1);

        g_string_append_printf(out,
            "    <disk type='file' device='disk'>\n"
            "      <driver name='qemu' type='qcow2'/>\n"
            "      <source file='%s'/>\n"
            "      <target dev='vda' bus='virtio'/>\n"
            "    </disk>\n", disk);
    }

    /*
     * The seed is a CD-ROM rather than a disk because that is what every
     * cloud image's NoCloud datasource expects to find, and because a
     * read-only device cannot be scribbled over by the guest.
     */
    if (self->seed_iso != NULL) {
        g_autofree gchar *seed = g_markup_escape_text(self->seed_iso, -1);

        g_string_append_printf(out,
            "    <disk type='file' device='cdrom'>\n"
            "      <driver name='qemu' type='raw'/>\n"
            "      <source file='%s'/>\n"
            "      <target dev='sda' bus='sata'/>\n"
            "      <readonly/>\n"
            "    </disk>\n", seed);
    }

    for (i = 0; mounts != NULL && i < mounts->len; i++) {
        ClawtMount *mount = g_ptr_array_index(mounts, i);
        g_autofree gchar *source = clawt_mount_resolved_source(mount);
        g_autofree gchar *escaped_source = NULL;
        g_autofree gchar *escaped_target = NULL;

        if (source == NULL)
            continue;

        /*
         * The same filter the seed applies, so the two cannot disagree
         * about which mounts a guest has.
         *
         * render_mounts() emits an fstab line only for CLAWT_MOUNT_VIRTIOFS
         * and this loop emitted a <filesystem> for every mount with a
         * source, whatever its type.  So `type: 9p` or `type: volume` on
         * a VM produced a virtiofs device the guest had no fstab entry
         * for -- the target simply absent, with nothing saying why, and
         * cloud-init reads its seed once so adding the entry later needs
         * a rebuild.  `type: volume` was worse: <source dir='myvol'/>
         * names a path that does not exist and virtiofsd fails the
         * domain start.
         *
         * Refused rather than silently converted: the operator asked for
         * a transport this backend does not implement, and quietly
         * giving them a different one is how the exchange came to have
         * five devices and two fstab entries.
         */
        if (clawt_mount_get_mount_type(mount) != CLAWT_MOUNT_VIRTIOFS) {
            g_warning("vm %s: mount %s has type '%s', which a VM does not "
                      "carry; it is not in the domain and not in the "
                      "guest's fstab. Use the default (virtiofs).",
                      clawt_computer_get_agent_id(CLAWT_COMPUTER(self)),
                      clawt_mount_get_target(mount),
                      clawt_enum_to_nick(CLAWT_TYPE_MOUNT_TYPE,
                                         (gint)clawt_mount_get_mount_type(mount)));
            continue;
        }

        escaped_source = g_markup_escape_text(source, -1);

        /*
         * The guest mounts by tag, not by path.
         *
         * The tag *was* the path, which qemu refuses over 36 bytes --
         * and it refuses the device, so the domain does not start:
         * "tag property must be 36 bytes or less" for
         * /mnt/clawtilla/exchange/ubuntu-tester, which is 37. Two of the
         * three agents that existed at the time fitted, which is why it
         * took a third name to surface.
         *
         * clawt_mount_tag() is shared with the seed that writes the
         * guest's fstab; two spellings of this would differ exactly once
         * and the share would simply not be there.
         */
        {
            g_autofree gchar *tag =
                clawt_mount_tag(clawt_mount_get_target(mount));

            escaped_target = g_markup_escape_text(tag, -1);
        }

        g_string_append_printf(out,
            "    <filesystem type='mount' accessmode='passthrough'>\n"
            "      <driver type='virtiofs'/>\n"
            "      <source dir='%s'/>\n"
            "      <target dir='%s'/>\n"
            "%s"
            "    </filesystem>\n",
            escaped_source, escaped_target,
            clawt_mount_get_mode(mount) == CLAWT_MOUNT_MODE_RO
                ? "      <readonly/>\n" : "");
    }

    /*
     * A GPU, and only when there is a desktop to draw with it.
     *
     * Without one the guest has no /dev/dri at all, and GDM says so --
     * "It appears that your system does not have a primary GPU!" -- and
     * then starts nothing. Everything above it looks healthy: cloud-init
     * finishes, gdm.service is active, the default target is graphical,
     * and the console sits on the boot log for ever because the boot log
     * is the only console there is.
     *
     * This was invisible for as long as it was, because the qemu backend
     * gets a VGA adapter from qemu by default and the libvirt backend
     * builds its XML from nothing. The feature worked on the backend it
     * was tested on and not on the default one.
     *
     * virtio rather than the older models: it is what a current GNOME on
     * Wayland wants, and every cloud image has the driver.
     */
    if (self->width > 0 && self->height > 0) {
        /*
         * The size the guest's GPU reports as its preferred mode, which
         * is what GNOME takes when there is no monitors.xml -- so the
         * screen is the right size before anything inside the guest has
         * run, and stays that way without a per-distribution file to
         * write.
         */
        g_string_append_printf(out,
            "    <video>\n"
            "      <model type='virtio' heads='1' primary='yes'>\n"
            "        <resolution x='%u' y='%u'/>\n"
            "      </model>\n"
            "    </video>\n",
            self->width, self->height);
    } else {
        g_string_append(out,
            "    <video>\n"
            "      <model type='virtio' heads='1' primary='yes'/>\n"
            "    </video>\n");
    }

    /*
     * Given to every VM, not only the ones with a desktop.
     *
     * A guest with no display device has no /dev/dri and no graphical
     * console, so virt-manager offers only the serial one -- which is the
     * boot log, for ever, whether or not anything is wrong. Somebody
     * looking at that cannot tell a broken guest from a working headless
     * one, and on a guest that *does* have a desktop it looked exactly
     * like GNOME failing to start.
     *
     * A headless VM costs a few megabytes for a framebuffer nobody reads,
     * and gains a console that shows its login prompt. That is the better
     * trade in both directions.
     *
     * Bound to loopback. A VM's screen is a live view of whatever the
     * agent is doing, and that does not belong on the network because a
     * default was convenient.
     *
     * And passworded (VENTURE #86), because loopback alone is not
     * enough: an agent's box with `runtime.network: open` shares the
     * host's network namespace and reaches 127.0.0.1 like anything
     * else.  The password here is replaced with a fresh one at every
     * start (clawt_vm_computer_prepare_vnc()); this one only means no
     * definition clawtilla writes is ever an open console.
     */
    {
        g_autofree gchar *password = vnc_password_ensure(self);

        if (password != NULL) {
            g_string_append_printf(out,
                "    <graphics type='vnc' port='-1' autoport='yes' "
                "listen='127.0.0.1' passwd='%s'/>\n", password);
            wipe_secret(&password);
        }
    }

    /*
     * User-mode networking either way, so no bridge appears on the host
     * that the user did not ask for.  Forwarding a port needs the passt
     * backend: libvirt's <portForward> is not supported for the SLIRP
     * one, where a domain asking for it is rejected outright.
     */
    if (self->forward_port > 0) {
        g_string_append_printf(out,
            "    <interface type='user'>\n"
            "      <backend type='passt'/>\n"
            "      <model type='virtio'/>\n"
            "      <portForward proto='tcp' address='127.0.0.1'>\n"
            "        <range start='%u' to='22'/>\n"
            "      </portForward>\n"
            "    </interface>\n", self->forward_port);
    } else {
        g_string_append(out,
            "    <interface type='user'>\n"
            "      <model type='virtio'/>\n"
            "    </interface>\n");
    }

    g_string_append(out,
        "    <console type='pty'/>\n"
        "  </devices>\n"
        "</domain>\n");

    return g_string_free(g_steal_pointer(&out), FALSE);
}

GStrv
clawt_vm_computer_build_qemu_argv(ClawtVmComputer *self,
                                  const gchar     *qmp_socket)
{
    GPtrArray *argv;
    GPtrArray *mounts;

    g_return_val_if_fail(CLAWT_IS_VM_COMPUTER(self), NULL);

    argv = g_ptr_array_new_with_free_func(g_free);
    mounts = clawt_computer_get_mounts(CLAWT_COMPUTER(self));

    /*
     * The resolved path, for the same reason the domain names one: a
     * bare name goes through the daemon's PATH, which is whatever the
     * shell that started clawtillad happened to have.
     */
    g_ptr_array_add(argv, g_strdup(self->emulator != NULL
                                       ? self->emulator
                                       : VM_EMULATOR_BINARY));
    g_ptr_array_add(argv, g_strdup("-machine"));
    g_ptr_array_add(argv, g_strdup("q35,accel=kvm:tcg"));

    /*
     * `max` rather than `host`, because the machine above falls back to
     * TCG and `-cpu host` is only valid under KVM. Either way it is the
     * fullest CPU available, which is what a current guest needs: qemu's
     * default is x86-64-v1 and RHEL 10 wants v3.
     */
    g_ptr_array_add(argv, g_strdup("-cpu"));
    g_ptr_array_add(argv, g_strdup("max"));
    g_ptr_array_add(argv, g_strdup("-smp"));
    g_ptr_array_add(argv, g_strdup_printf("%u", self->cpus));
    g_ptr_array_add(argv, g_strdup("-m"));
    g_ptr_array_add(argv, g_strdup_printf("%u", self->memory_mb));

    /* Headless: nothing here needs a display, and one would grab focus. */
    g_ptr_array_add(argv, g_strdup("-nographic"));

    /*
     * The GPU is named rather than left to qemu's default.
     *
     * -nographic disables the *host* window and leaves the guest a VGA
     * adapter, which is why a desktop worked here while the libvirt
     * backend -- which builds its devices from nothing -- gave the guest
     * no /dev/dri and no session at all. An accidental default that
     * happens to be right is what kept that hidden, so both backends now
     * say what they mean.
     */
    g_ptr_array_add(argv, g_strdup("-vga"));
    g_ptr_array_add(argv, g_strdup("none"));
    g_ptr_array_add(argv, g_strdup("-device"));

    if (self->width > 0 && self->height > 0)
        g_ptr_array_add(argv,
            g_strdup_printf("virtio-gpu-pci,xres=%u,yres=%u",
                            self->width, self->height));
    else
        g_ptr_array_add(argv, g_strdup("virtio-gpu-pci"));
    g_ptr_array_add(argv, g_strdup("-no-reboot"));

    if (mounts != NULL && mounts->len > 0) {
        /*
         * Same shared-memory requirement as the libvirt path, spelled the
         * way QEMU wants it.
         */
        g_ptr_array_add(argv, g_strdup("-object"));
        g_ptr_array_add(argv,
            g_strdup_printf("memory-backend-memfd,id=mem,size=%uM,share=on",
                            self->memory_mb));
        g_ptr_array_add(argv, g_strdup("-numa"));
        g_ptr_array_add(argv, g_strdup("node,memdev=mem"));
    }

    if (self->overlay != NULL || self->image != NULL) {
        g_ptr_array_add(argv, g_strdup("-drive"));
        g_ptr_array_add(argv,
            g_strdup_printf("file=%s,if=virtio,format=qcow2",
                            self->overlay != NULL ? self->overlay
                                                  : self->image));
    }

    if (self->seed_iso != NULL) {
        g_ptr_array_add(argv, g_strdup("-drive"));
        g_ptr_array_add(argv,
            g_strdup_printf("file=%s,media=cdrom,readonly=on",
                            self->seed_iso));
    }

    /*
     * Shares are refused here rather than half-built.
     *
     * `-chardev socket,path=...` connects as a *client*, and nothing on
     * this path ever started a virtiofsd to listen on that socket -- so
     * qemu failed to connect and exited before the guest existed. It
     * went unnoticed for as long as nothing had a mount by default; the
     * moment the workspace and the exchange became defaults, every VM on
     * this backend would have refused to start, which is a far worse
     * failure than not having the share.
     *
     * libvirt is the default backend and starts a virtiofsd per
     * <filesystem> itself. Saying so names the setting that fixes it,
     * rather than leaving somebody to wonder why the same agent works on
     * one backend and not the other.
     */
    if (mounts != NULL && mounts->len > 0)
        g_warning("vm %s: the qemu backend shares no directories -- it has "
                  "no virtiofsd of its own. %u share%s will be missing; set "
                  "computer.vm.backend to libvirt for them.",
                  self->domain, mounts->len,
                  mounts->len == 1 ? "" : "s");

    /*
     * User-mode networking, with SSH forwarded from a port picked on the
     * host, so commands can be run without configuring a bridge the user
     * did not ask for.  The port is chosen before qemu starts rather than
     * left to qemu -- hostfwd with port 0 does let the kernel pick, but
     * nothing then reports which port it picked.
     */
    g_ptr_array_add(argv, g_strdup("-netdev"));

    if (self->forward_port > 0)
        g_ptr_array_add(argv,
            g_strdup_printf("user,id=net0,hostfwd=tcp:127.0.0.1:%u-:22",
                            self->forward_port));
    else
        g_ptr_array_add(argv, g_strdup("user,id=net0"));

    g_ptr_array_add(argv, g_strdup("-device"));
    g_ptr_array_add(argv, g_strdup("virtio-net-pci,netdev=net0"));

    if (qmp_socket != NULL) {
        g_ptr_array_add(argv, g_strdup("-qmp"));
        g_ptr_array_add(argv,
            g_strdup_printf("unix:%s,server=on,wait=off", qmp_socket));
    }

    g_ptr_array_add(argv, NULL);

    return (GStrv)g_ptr_array_free(argv, FALSE);
}

/* ── Lifecycle ───────────────────────────────────────────────────── */

/*
 * The one door to the vm_virtmanager module.  Every libvirt question and
 * every libvirt action goes through here, so a test's stand-in answers
 * all of them or none -- a start that read the state from the stand-in
 * and then started the real libvirt would prove nothing.
 *
 * The connection is made when the module instance is *constructed*, so
 * the URI has to be given when it is loaded rather than with the action.
 * Passed as an ordinary parameter it is silently ignored, the module
 * falls back to qemu:///system -- which an unprivileged user cannot
 * reach -- and every single action fails with "not connected to
 * libvirt", including the define that would have created the domain.
 */
static GHashTable *
libvirt_invoke(ClawtVmComputer  *self,
               const gchar      *action,
               GHashTable       *params,
               GError          **error)
{
    if (self->libvirt_func != NULL)
        return self->libvirt_func(self, action, params, self->libvirt_data,
                                  error);

    if (self->bridge == NULL) {
        g_set_error_literal(error, CLAWT_ERROR,
                            CLAWT_ERROR_COMPUTER_PROVISION,
                            "the libvirt backend needs podomation's "
                            "vm_virtmanager module");
        return NULL;
    }

    if (!clawt_pod_bridge_load_module_for(self->bridge, "vm_virtmanager",
                                          self->uri, error))
        return NULL;

    return clawt_pod_bridge_call_for(self->bridge, "vm_virtmanager",
                                     self->uri, action, params, error);
}

/* Whether the computer can ask libvirt anything at all. */
static gboolean
libvirt_reachable(ClawtVmComputer *self)
{
    if (self->libvirt_func != NULL)
        return TRUE;

    return self->bridge != NULL &&
           clawt_pod_bridge_load_module_for(self->bridge, "vm_virtmanager",
                                            self->uri, NULL);
}

static gboolean
libvirt_call(ClawtVmComputer  *self,
             const gchar      *action,
             GHashTable       *extra,
             GError          **error)
{
    g_autoptr(GHashTable) params = NULL;
    g_autoptr(GHashTable) result = NULL;

    params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    g_hash_table_insert(params, g_strdup("domain"), g_strdup(self->domain));

    if (extra != NULL) {
        GHashTableIter iter;
        gpointer key;
        gpointer value;

        g_hash_table_iter_init(&iter, extra);
        while (g_hash_table_iter_next(&iter, &key, &value))
            g_hash_table_insert(params, g_strdup(key), g_strdup(value));
    }

    result = libvirt_invoke(self, action, params, error);

    return result != NULL;
}

/*
 * Where this VM's overlay, generated key, seed and remembered host keys
 * live.  One directory per agent, so removing an agent removes its guest.
 */
static gchar *
vm_state_dir(ClawtVmComputer *self)
{
    const gchar *agent_id = clawt_computer_get_agent_id(CLAWT_COMPUTER(self));

    return g_build_filename(g_get_user_data_dir(), "clawtilla", "vms",
                            agent_id != NULL ? agent_id : "agent", NULL);
}

/*
 * The base image an overlay was built on, as qcow2 recorded it.
 *
 * Asked of qemu-img rather than remembered separately, because the
 * overlay is the thing that has to be right: a note beside it could say
 * one image while the file itself referenced another.
 *
 * The return value says whether the question could be *answered*, which
 * is not the same as the answer.  qemu-img refuses an image a running
 * guest holds -- `Failed to get shared "write" lock` -- and treating
 * that as "the backing file is something else" deleted the disk of a
 * running VM. Unknown is not different.
 */
static gboolean
overlay_backing_file(const gchar  *overlay,
                     gchar       **backing,
                     guint64      *virtual_size,
                     gchar       **why_not)
{
    g_autoptr(GSubprocess) process = NULL;
    g_autoptr(JsonParser) parser = NULL;
    g_autofree gchar *output = NULL;
    g_autofree gchar *failure = NULL;
    JsonObject *root;

    *backing = NULL;

    process = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                               G_SUBPROCESS_FLAGS_STDERR_PIPE, NULL,
                               "qemu-img", "info", "--output=json", overlay,
                               NULL);

    if (process == NULL) {
        if (why_not != NULL)
            *why_not = g_strdup("qemu-img could not be run");
        return FALSE;
    }

    if (!g_subprocess_communicate_utf8(process, NULL, NULL, &output,
                                       &failure, NULL) ||
        g_subprocess_get_exit_status(process) != 0) {
        if (why_not != NULL)
            *why_not = g_strdup(
                (failure != NULL && *g_strstrip(failure) != '\0')
                    ? failure : "qemu-img could not read it");
        return FALSE;
    }

    parser = json_parser_new();

    if (!json_parser_load_from_data(parser, output, -1, NULL)) {
        if (why_not != NULL)
            *why_not = g_strdup("qemu-img said something unparseable");
        return FALSE;
    }

    root = json_node_get_object(json_parser_get_root(parser));

    if (root == NULL) {
        if (why_not != NULL)
            *why_not = g_strdup("qemu-img said something unparseable");
        return FALSE;
    }

    /*
     * full-backing-filename is the resolved path; backing-filename is
     * whatever was written into the file, which may be relative.  A
     * plain image with neither is answered as NULL, which is a real
     * answer: it has no base.
     */
    if (json_object_has_member(root, "full-backing-filename"))
        *backing = g_strdup(
            json_object_get_string_member(root, "full-backing-filename"));
    else if (json_object_has_member(root, "backing-filename"))
        *backing = g_strdup(
            json_object_get_string_member(root, "backing-filename"));

    /*
     * The size the guest sees, which for an overlay is its own and not
     * the base's -- an overlay may be larger, and that is how a 5 GB
     * cloud image ends up as a disk worth installing anything on.
     */
    if (virtual_size != NULL && json_object_has_member(root, "virtual-size"))
        *virtual_size =
            (guint64)json_object_get_int_member(root, "virtual-size");

    return TRUE;
}

/*
 * What libvirt thinks the domain is doing, or %NULL if it does not know
 * of one.
 */
static gchar *
libvirt_domain_state(ClawtVmComputer *self)
{
    g_autoptr(GHashTable) params = NULL;
    g_autoptr(GHashTable) result = NULL;
    const gchar *state;

    if (!libvirt_reachable(self))
        return NULL;

    /* Same reason: asking after a domain that is gone is loud. */
    if (!libvirt_has_domain(self, NULL))
        return NULL;

    params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    g_hash_table_insert(params, g_strdup("domain"), g_strdup(self->domain));

    result = libvirt_invoke(self, "get_info", params, NULL);

    if (result == NULL)
        return NULL;

    state = g_hash_table_lookup(result, "state");

    return state != NULL ? g_strdup(state) : NULL;
}

/*
 * Whether libvirt's state for a domain names a guest that is up -- one
 * with a QEMU process, and so a VNC server holding the password it was
 * created with.
 *
 * Only "shutoff" is down.  NULL is a domain libvirt does not hold, or one
 * it could not be asked about, and is answered as down here because
 * there is nothing to adopt; the callers that must tell the two apart
 * ask libvirt_has_domain() first.  Every other state -- running, blocked,
 * paused, pmsuspended, a guest in the middle of shutting down, a crashed
 * guest libvirt preserved, and any state this build has never heard of
 * -- is a guest that is there, which is the safe reading: treating a
 * paused guest as stopped is what replaced its password and left it
 * paused (VENTURE #129).
 */
static gboolean
libvirt_state_is_active(const gchar *state)
{
    return state != NULL && g_strcmp0(state, "shutoff") != 0;
}

/* Up and running guest code: nothing to resume, and a shutdown is heard. */
static gboolean
libvirt_state_is_running(const gchar *state)
{
    return g_strcmp0(state, "running") == 0 ||
           g_strcmp0(state, "blocked") == 0;
}

/*
 * Up, but with its CPUs stopped: virsh suspend, a libvirt that paused it
 * for an I/O error or a full disk, or a guest that suspended itself to
 * RAM.  It answers neither a start, which libvirt refuses on an active
 * domain, nor an ACPI shutdown, which nothing inside is running to hear.
 */
static gboolean
libvirt_state_is_held(const gchar *state)
{
    return g_strcmp0(state, "paused") == 0 ||
           g_strcmp0(state, "pmsuspended") == 0;
}

/*
 * The UUID libvirt already holds for this domain, if it holds one.
 *
 * libvirt refuses to redefine a name under a different UUID, and a
 * domain defined before clawtilla started supplying one has whatever
 * libvirt invented at the time. Adopting it is what lets an agent
 * created by an older build carry on working -- the alternative is
 * undefining somebody's domain, which is a great deal ruder.
 */
/*
 * Whether libvirt has a domain of this name.
 *
 * Asked with list_domains rather than by looking the name up, because
 * looking up one that is not there is *loud*: the module tries the name,
 * then tries the same string as a UUID, and libvirt logs both failures
 * to stderr. On a first provision -- the most ordinary path there is --
 * that put two alarming lines on the daemon's console:
 *
 *   Domain not found: no domain with matching name 'clawt-x'
 *   Invalid UUID
 *
 * Neither meant anything was wrong.
 */
/*
 * Whether libvirt has this domain -- and whether it was able to say.
 *
 * @out_known, when it is not %NULL, comes back %FALSE for every way of
 * failing to ask: no bridge, a module that will not load, a call that
 * fails, a reply with no domain list in it, or a reply that is not the
 * JSON array it should be.  Only a list that was read and searched sets
 * it %TRUE.
 *
 * It used to answer plain %FALSE for all five, and the callers spent
 * that as "there is no such domain".  Teardown then skipped the
 * undefine and unlinked overlay.qcow2, so a libvirtd that was merely
 * unreachable turned removing a computer into deleting the disk of a
 * guest that might have been running -- and stop reported such a guest
 * as cleanly stopped.  Unknown is not different: this project deleted a
 * running VM's disk once already by reading one as the other, and the
 * container backend distinguishes a 404 from every other failure for
 * exactly this reason.
 */
static gboolean
libvirt_has_domain(ClawtVmComputer *self, gboolean *out_known)
{
    g_autoptr(GHashTable) params = NULL;
    g_autoptr(GHashTable) result = NULL;
    g_autoptr(JsonParser) parser = NULL;
    const gchar *domains;
    JsonArray *array;
    guint i;

    if (out_known != NULL)
        *out_known = FALSE;

    if (!libvirt_reachable(self))
        return FALSE;

    params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    g_hash_table_insert(params, g_strdup("state"), g_strdup("all"));

    result = libvirt_invoke(self, "list_domains", params, NULL);

    if (result == NULL)
        return FALSE;

    domains = g_hash_table_lookup(result, "domains");

    if (domains == NULL)
        return FALSE;

    parser = json_parser_new();

    if (!json_parser_load_from_data(parser, domains, -1, NULL))
        return FALSE;

    if (json_node_get_node_type(json_parser_get_root(parser)) !=
        JSON_NODE_ARRAY)
        return FALSE;

    /* Asked, and answered: from here a FALSE means it is not there. */
    if (out_known != NULL)
        *out_known = TRUE;

    array = json_node_get_array(json_parser_get_root(parser));

    for (i = 0; i < json_array_get_length(array); i++) {
        JsonObject *entry = json_array_get_object_element(array, i);

        if (entry != NULL && json_object_has_member(entry, "name") &&
            g_strcmp0(json_object_get_string_member(entry, "name"),
                      self->domain) == 0)
            return TRUE;
    }

    return FALSE;
}

/*
 * The domain's definition as libvirt holds it.
 *
 * Split out from the UUID reader, which was the only caller: what the
 * shares check needs is the same fetch and a different question, and two
 * copies of "ask vm_virtmanager for the XML" would be two places to get
 * the missing-domain case wrong.
 */
static gchar *
libvirt_domain_xml(ClawtVmComputer *self)
{
    return libvirt_domain_xml_full(self, FALSE);
}

/*
 * As libvirt_domain_xml(), or with @inactive the persistent definition
 * rather than the running guest's -- what a redefine has to start from,
 * because the live XML carries what libvirt filled in for this boot.
 */
static gchar *
libvirt_domain_xml_full(ClawtVmComputer *self, gboolean inactive)
{
    g_autoptr(GHashTable) params = NULL;
    g_autoptr(GHashTable) result = NULL;
    const gchar *xml;

    if (!libvirt_reachable(self))
        return NULL;

    /*
     * Only ask about a domain that is there. A VM the user removed --
     * or one that never existed -- is a normal thing to find, and is
     * answered by building it from scratch rather than by complaining.
     */
    if (!libvirt_has_domain(self, NULL))
        return NULL;

    params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    g_hash_table_insert(params, g_strdup("domain"), g_strdup(self->domain));

    if (inactive)
        g_hash_table_insert(params, g_strdup("inactive"), g_strdup("true"));

    result = libvirt_invoke(self, "get_xml", params, NULL);

    if (result == NULL)
        return NULL;

    xml = g_hash_table_lookup(result, "xml");

    return (xml != NULL) ? g_strdup(xml) : NULL;
}

static gchar *
libvirt_domain_uuid(ClawtVmComputer *self)
{
    g_autofree gchar *xml = libvirt_domain_xml(self);
    const gchar *open;
    const gchar *close;

    if (xml == NULL)
        return NULL;

    open = strstr(xml, "<uuid>");

    if (open == NULL)
        return NULL;

    open += strlen("<uuid>");
    close = strstr(open, "</uuid>");

    if (close == NULL)
        return NULL;

    return g_strndup(open, (gsize)(close - open));
}

/*
 * The configured disk size in bytes.
 */
static guint64
disk_bytes(ClawtVmComputer *self)
{
    return (guint64)self->disk_gb * 1024 * 1024 * 1024;
}

/*
 * Brings an existing overlay up to the configured size.
 *
 * Growing a qcow2 is safe and instant -- it writes a larger size into the
 * header and nothing else -- and the guest's own filesystem follows on the
 * next boot, because cloud-init runs growpart every time rather than only
 * on the first.
 *
 * Shrinking is refused rather than done.  qemu-img will happily discard
 * everything past the new end, and a number being edited downwards in a
 * config file is not consent to lose whatever was living there.  The VM
 * keeps the disk it has and says why.
 */
static gboolean
resize_overlay(ClawtVmComputer *self, guint64 have, GError **error)
{
    g_autoptr(GSubprocess) process = NULL;
    g_autofree gchar *size = NULL;
    guint64 want = disk_bytes(self);

    /*
     * A size qemu-img did not report reads as zero, and guessing from it
     * would mean resizing on no information at all.
     */
    if (have == 0 || want == have)
        return TRUE;

    if (want < have) {
        g_warning("vm %s: computer.vm.disk_gb is %u GB but the disk is "
                  "already %.0f GB. It is left as it is -- shrinking a "
                  "disk throws away whatever was past the new end, which "
                  "is not something a config edit should do silently.",
                  self->domain, self->disk_gb,
                  (gdouble)have / (1024.0 * 1024.0 * 1024.0));
        return TRUE;
    }

    size = g_strdup_printf("%" G_GUINT64_FORMAT, want);

    process = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
                               G_SUBPROCESS_FLAGS_STDERR_PIPE,
                               error,
                               "qemu-img", "resize", self->overlay, size,
                               NULL);

    if (process == NULL) {
        g_prefix_error(error, "growing the VM disk: ");
        return FALSE;
    }

    if (!g_subprocess_wait_check(process, NULL, error)) {
        g_prefix_error(error, "qemu-img could not grow %s to %u GB: ",
                       self->overlay, self->disk_gb);
        return FALSE;
    }

    g_message("vm %s: disk grown to %u GB; the guest's filesystem follows "
              "on its next boot", self->domain, self->disk_gb);

    return TRUE;
}

/*
 * Creates the writable overlay.
 *
 * The base image is never written to, so several agents can share one and a
 * botched session is thrown away by deleting one file rather than
 * reinstalling.
 */
static gboolean
ensure_overlay(ClawtVmComputer *self, GError **error)
{
    g_autofree gchar *state_dir = NULL;
    g_autofree gchar *known_hosts = NULL;
    g_autofree gchar *superseded = NULL;
    g_autofree gchar *size = NULL;
    g_autoptr(GSubprocess) process = NULL;

    if (self->image == NULL)
        return TRUE;

    state_dir = vm_state_dir(self);

    if (!clawt_ensure_dir(state_dir, 0700, error))
        return FALSE;

    g_free(self->overlay);
    self->overlay = g_build_filename(state_dir, "overlay.qcow2", NULL);
    known_hosts = g_build_filename(state_dir, "known_hosts", NULL);

    /*
     * A base that is not there cannot back anything, and the error qemu
     * gives later names a backing file rather than the setting that
     * chose it.
     */
    if (!g_file_test(self->image, G_FILE_TEST_EXISTS)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION,
                    "the disk image %s is not there. Fetch it with "
                    "`clawtilla image vm get`, or point "
                    "computer.vm.image at one that exists.", self->image);
        return FALSE;
    }

    if (g_file_test(self->overlay, G_FILE_TEST_EXISTS)) {
        g_autofree gchar *backing = NULL;
        g_autofree gchar *why_not = NULL;
        guint64 have = 0;

        /*
         * Cannot tell?  Then leave it alone.
         *
         * The commonest reason by far is that a guest is running and
         * holding the image, and qemu-img refuses to open it. Reading
         * that as "the base changed" deleted the disk out from under a
         * running VM -- which kept going on the unlinked inode while the
         * file on disk was replaced by an empty one. Unknown is not
         * different, and nothing here is worth destroying a guest over.
         */
        if (!overlay_backing_file(self->overlay, &backing, &have, &why_not)) {
            g_message("vm %s: leaving the existing disk alone; its base "
                      "could not be read (%s)",
                      self->domain,
                      why_not != NULL ? why_not : "no reason given");
            return TRUE;
        }

        if (g_strcmp0(backing, self->image) == 0)
            return resize_overlay(self, have, error);

        /*
         * Genuinely a different base.  Keeping the overlay would leave
         * the VM booting the old one for ever while the config said
         * otherwise -- a setting that silently does nothing.
         *
         * The old disk is moved aside rather than deleted. Everything
         * installed inside that VM is in it, and a config line changing
         * is a poor reason for that to be unrecoverable. An agent's own
         * work lives in its workspace on the host, which this never
         * touches.
         */
        superseded = g_build_filename(state_dir, "overlay-superseded.qcow2",
                                      NULL);
        g_unlink(superseded);

        if (g_rename(self->overlay, superseded) != 0) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION,
                        "the disk image changed, but the old guest could "
                        "not be moved aside: %s", g_strerror(errno));
            return FALSE;
        }

        g_warning("vm %s: the disk image changed from %s to %s. The old "
                  "guest is at %s -- delete it when you are sure you do "
                  "not want it. Its workspace on the host is untouched.",
                  self->domain,
                  backing != NULL ? backing : "an image with no base",
                  self->image, superseded);

        g_unlink(known_hosts);
    }

    /*
     * The size is given explicitly rather than inherited from the base.
     *
     * A cloud image's own disk is a few gigabytes, which is enough to
     * boot and nothing else: a desktop, a toolchain and a couple of
     * container images fill it and the guest starts failing in ways that
     * look nothing like a full disk. qcow2 only occupies what is
     * written, so asking for more costs nothing until it is used, and
     * cloud-init's growpart extends the guest's filesystem to match on
     * first boot.
     */
    size = g_strdup_printf("%" G_GUINT64_FORMAT, disk_bytes(self));

    process = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
                               G_SUBPROCESS_FLAGS_STDERR_PIPE,
                               error,
                               "qemu-img", "create", "-f", "qcow2",
                               "-F", "qcow2", "-b", self->image,
                               self->overlay, size, NULL);

    if (process == NULL) {
        g_prefix_error(error, "creating the VM overlay: ");
        return FALSE;
    }

    if (!g_subprocess_wait_check(process, NULL, error)) {
        g_prefix_error(error, "qemu-img could not create %s: ",
                       self->overlay);
        return FALSE;
    }

    /*
     * A new overlay is a new guest with a new host key.  Keeping the old
     * one would make every later connection look like an attack and be
     * refused, which reads as "SSH broke" rather than "the VM is new".
     */
    g_unlink(known_hosts);

    return TRUE;
}

/* Whether nothing listens on @port of the loopback; -1 cannot be said. */
static gint
loopback_port_is_free(guint port)
{
    g_autoptr(GSocket) probe = NULL;
    g_autoptr(GInetAddress) loopback = NULL;
    g_autoptr(GSocketAddress) wanted = NULL;
    g_autoptr(GError) error = NULL;

    probe = g_socket_new(G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM,
                         G_SOCKET_PROTOCOL_TCP, NULL);

    if (probe == NULL)
        return -1;

    loopback = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
    wanted = g_inet_socket_address_new(loopback, (guint16)port);

    if (g_socket_bind(probe, wanted, TRUE, &error))
        return 1;

    return g_error_matches(error, G_IO_ERROR, G_IO_ERROR_ADDRESS_IN_USE)
           ? 0 : -1;
}

/*
 * Bind port 0, read back what the kernel handed out, then let go.
 * qemu's own hostfwd accepts port 0 and will do the same thing, but
 * nothing then reports which port it chose -- which is precisely how
 * this went unreachable in the first place.
 *
 * Something else can take the port in the window before the VM binds it.
 * Losing that race is loud: the VM refuses to start.
 */
static guint
pick_loopback_port(GError **error)
{
    g_autoptr(GSocket) probe = NULL;
    g_autoptr(GInetAddress) loopback = NULL;
    g_autoptr(GSocketAddress) wanted = NULL;
    g_autoptr(GSocketAddress) bound = NULL;

    probe = g_socket_new(G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM,
                         G_SOCKET_PROTOCOL_TCP, error);

    if (probe == NULL)
        return 0;

    loopback = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
    wanted = g_inet_socket_address_new(loopback, 0);

    if (!g_socket_bind(probe, wanted, TRUE, error))
        return 0;

    bound = g_socket_get_local_address(probe, error);

    if (bound == NULL)
        return 0;

    return g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(bound));
}

/* The recorded port, or 0 when there is none. */
static guint
read_ssh_port(ClawtVmComputer *self)
{
    g_autofree gchar *state_dir = vm_state_dir(self);
    g_autofree gchar *path = g_build_filename(state_dir, "ssh-port", NULL);
    g_autofree gchar *recorded = NULL;
    guint64 parsed;

    if (!g_file_get_contents(path, &recorded, NULL, NULL) ||
        !g_ascii_string_to_unsigned(g_strstrip(recorded), 10, 1, 65535,
                                    &parsed, NULL))
        return 0;

    return (guint)parsed;
}

/* Records @port and makes it the one this object dials. */
static gboolean
record_ssh_port(ClawtVmComputer *self, guint port, GError **error)
{
    g_autofree gchar *state_dir = vm_state_dir(self);
    g_autofree gchar *path = g_build_filename(state_dir, "ssh-port", NULL);
    g_autofree gchar *text = g_strdup_printf("%u\n", port);

    if (!clawt_write_file_atomic(path, text, -1, 0600, FALSE, error))
        return FALSE;

    self->forward_port = port;
    self->ssh_port = port;

    return TRUE;
}

/*
 * Picks the host port that reaches the guest's SSH, once, and records it.
 *
 * It has to survive a restart: a libvirt domain is defined with the port
 * written into its XML, so choosing a fresh one next time would leave the
 * daemon dialling a port nothing is listening on.
 *
 * The file is the record and self->ssh_port is a cache of it.  A rebuild
 * tears the file down with the domain and records a fresh port through
 * whatever object ran the provisioning -- the handler builds its own --
 * so an object that learned the port earlier is holding the number of a
 * machine that no longer exists.  The dial path re-reads the record
 * (refresh_forwarded_port()) rather than trusting any object's memory.
 */
static gboolean
ensure_ssh_forward(ClawtVmComputer *self, GError **error)
{
    g_autofree gchar *state_dir = vm_state_dir(self);
    guint port;

    if (!clawt_ensure_dir(state_dir, 0700, error))
        return FALSE;

    port = read_ssh_port(self);

    if (port > 0) {
        self->forward_port = port;
        self->ssh_port = port;
        return TRUE;
    }

    port = pick_loopback_port(error);

    return port > 0 && record_ssh_port(self, port, error);
}

/*
 * Moves the forward of a guest that is off to another port when something
 * else has taken the recorded one since the last boot.
 *
 * The record is kept for the life of the machine and nothing holds the
 * port while the guest is down, so another program could be handed it --
 * and then every start failed, for ever, on an address in use.  Only ever
 * asked about a guest known to be off: a running one holds the port
 * itself.  Anything but a plain "in use" leaves the port alone.
 *
 * Returns the port it moved from, 0 when there was nothing to move or
 * @error is set.
 */
static guint
move_taken_forward(ClawtVmComputer *self, GError **error)
{
    guint port;
    guint fresh;

    /* The config named the route; there is no forward of ours. */
    if (self->route_pinned)
        return 0;

    port = read_ssh_port(self);

    if (port == 0 || loopback_port_is_free(port) != 0)
        return 0;

    fresh = pick_loopback_port(error);

    if (fresh == 0 || !record_ssh_port(self, fresh, error))
        return 0;

    g_message("vm %s: something else on this machine is using port %u, so "
              "the guest's ssh is forwarded from %u now", self->domain, port,
              fresh);

    return port;
}

/*
 * @xml with its ssh forward moved to the recorded port, as libvirt dumps
 * the element: attributes in either quote.  %NULL when it has no such
 * forward -- a guest defined without passt has none.
 */
static gchar *
xml_with_forward(ClawtVmComputer *self, const gchar *xml, guint from)
{
    g_autofree gchar *pattern = g_strdup_printf(
        "(<range\\s+start=['\"])%u(['\"]\\s+to=['\"]22['\"])", from);
    g_autofree gchar *with = g_strdup_printf("\\g<1>%u\\g<2>",
                                             self->forward_port);
    g_autoptr(GRegex) regex = g_regex_new(pattern, 0, 0, NULL);

    if (regex == NULL || !g_regex_match(regex, xml, 0, NULL))
        return NULL;

    return g_regex_replace(regex, xml, -1, 0, with, 0, NULL);
}

/*
 * Arranges for there to be an address that reaches the guest.
 */
static gboolean
ensure_ssh_route(ClawtVmComputer *self, GError **error)
{
    /*
     * libvirt can only forward a port through passt: <portForward> is not
     * supported for the SLIRP backend.  Without passt the VM is still
     * worth having -- it boots, it has its mounts, it can be snapshotted
     * -- so this is an unreachable guest and a warning saying so, not a
     * refusal to provision.
     */
    if (self->backend == CLAWT_VM_BACKEND_LIBVIRT) {
        g_autofree gchar *passt = g_find_program_in_path("passt");

        if (passt == NULL) {
            g_warning("vm %s: passt is not installed, so no port can be "
                      "forwarded to the guest and commands will not run in "
                      "it. Install passt (Fedora: passt), or set "
                      "computer.vm.ssh_host to an address that already "
                      "reaches this VM.", self->domain);
            return TRUE;
        }
    }

    if (!ensure_ssh_forward(self, error))
        return FALSE;

    g_free(self->ssh_host);
    self->ssh_host = g_strdup("127.0.0.1");

    /* A new boot is a new /tmp, and a fresh chance to deliver the
     * update unit to a guest that predates it. */
    self->frames_prepared = FALSE;
    self->desktop_maintained = FALSE;

    return TRUE;
}

/*
 * Gives the guest a login.
 *
 * A distribution's cloud image ships with no account, no password and no
 * authorized key: it expects a datasource to hand it those on first boot.
 * Skipping this leaves a VM that boots perfectly and cannot be entered,
 * which looks exactly like a VM that failed to boot.
 */
/*
 * Works out which key reaches the guest, without touching the guest.
 *
 * Separate from the seed because the two have very different
 * preconditions.  Building a seed is only meaningful before a guest has
 * booted; knowing where its key file is matters every time a command is
 * run, including against a VM that has been up for days.
 *
 * They were one function, and provisioning skips seed-building entirely
 * for a running domain -- correctly, since rebuilding a running guest's
 * disk destroys it. But that skipped this too, so a daemon restarted
 * against a running VM held no key path at all, built an ssh command with
 * no -i, and every exec came back "Permission denied (publickey)" for a
 * key sitting in the state directory that worked perfectly by hand.
 */
static gboolean
ensure_ssh_key(ClawtVmComputer *self, GError **error)
{
    g_autofree gchar *state_dir = NULL;

    if (self->ssh_pubkey != NULL)
        return TRUE;

    state_dir = vm_state_dir(self);

    if (!clawt_ensure_dir(state_dir, 0700, error))
        return FALSE;

    if (self->ssh_key != NULL) {
        /*
         * A key named in the config belongs to the user.  It is read, and
         * never generated over.
         */
        g_free(self->ssh_pubkey);
        self->ssh_pubkey = clawt_cloud_init_public_key(self->ssh_key, error);

        return self->ssh_pubkey != NULL;
    }

    {
        const gchar *agent_id =
            clawt_computer_get_agent_id(CLAWT_COMPUTER(self));
        g_autofree gchar *comment = NULL;
        gchar *key_path = NULL;
        gchar *public_key = NULL;

        comment = g_strdup_printf("clawtilla-%s",
                                  agent_id != NULL ? agent_id : "agent");

        if (!clawt_cloud_init_ensure_key(state_dir, comment, &key_path,
                                         &public_key, error))
            return FALSE;

        g_free(self->ssh_key);
        self->ssh_key = key_path;
        g_free(self->ssh_pubkey);
        self->ssh_pubkey = public_key;
    }

    return TRUE;
}

static gboolean
ensure_cloud_init(ClawtVmComputer *self, GError **error)
{
    g_autofree gchar *state_dir = NULL;
    g_autofree gchar *seed = NULL;

    if (!self->cloud_init)
        return TRUE;

    state_dir = vm_state_dir(self);

    if (!clawt_ensure_dir(state_dir, 0700, error))
        return FALSE;

    if (!ensure_ssh_key(self, error))
        return FALSE;

    /* The family from the image, for a guest the desktop does not place. */
    seed = clawt_cloud_init_write_seed_flavour(
        state_dir, self->domain,
        self->ssh_user != NULL ? self->ssh_user : "root",
        self->ssh_pubkey, self->domain, self->desktop,
        clawt_computer_get_mounts(CLAWT_COMPUTER(self)),
        (const gchar *const *)self->packages,
        clawt_vm_image_flavour(self->image), error);

    if (seed == NULL)
        return FALSE;

    clawt_vm_computer_set_seed_iso(self, seed);

    return TRUE;
}

/*
 * The qemus this process started, by domain (VENTURE #1014).
 *
 * The process's and not the computer object's, because there is more than
 * one of those: `computer start` of a stopped agent builds one for the
 * length of the verb, and while the child was that object's, freeing it
 * killed the machine it had just started -- and the agent's own object,
 * made later, would have run a second qemu on the same disk.  Any object
 * for the domain finds it here.
 *
 * Ended with clawt_vm_computer_end_qemus(), when the daemon stops.
 */
static GMutex qemus_lock;
static GHashTable *qemus = NULL;       /* domain -> GSubprocess */

/* Where a guest's qemu listens for QMP. */
static gchar *
qemu_socket_path(ClawtVmComputer *self)
{
    return g_build_filename(g_get_user_runtime_dir(), "clawtilla", "vm",
                            self->domain, NULL);
}

/*
 * Whether no qemu of somebody else's runs @self's guest.
 *
 * A daemon that was killed leaves its qemus behind, and this process has
 * no child to show for them -- only the QMP socket, which answers for as
 * long as one is there.  Nothing listening is the one answer that means
 * no: any other failure to connect is not knowing, and callers are about
 * to start a second qemu on the disk, call the guest stopped, or delete
 * it.  Ask only when qemu_find() has none.
 */
static gboolean
qemu_check_no_stray(ClawtVmComputer *self, GError **error)
{
    g_autofree gchar *path = qemu_socket_path(self);
    struct sockaddr_un address;
    struct ucred peer;
    socklen_t length = sizeof peer;
    gint fd;
    gint failed = 0;

    memset(&address, 0, sizeof address);
    address.sun_family = AF_UNIX;
    /* Too long for a socket is too long for qemu to have made it. */
    if (g_strlcpy(address.sun_path, path, sizeof address.sun_path) >=
        sizeof address.sun_path)
        return TRUE;

    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0 || connect(fd, (struct sockaddr *)&address,
                          sizeof address) != 0)
        failed = errno;

    memset(&peer, 0, sizeof peer);
    if (failed == 0 &&
        getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &length) != 0)
        peer.pid = 0;
    if (fd >= 0)
        close(fd);

    if (failed == ENOENT || failed == ECONNREFUSED)
        return TRUE;

    if (failed == 0)
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION,
                    "a qemu this daemon did not start (pid %d) is running "
                    "%s and holds its disk, most likely left by a daemon "
                    "that was killed; end it, then try again",
                    (gint)peer.pid, self->domain);
    else
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION,
                    "whether a qemu is running %s is unknown: %s: %s",
                    self->domain, path, g_strerror(failed));

    return FALSE;
}

/* One qemu start at a time, from the look at who is running to its proof. */
static GMutex qemu_start_lock;

/* GLib reaps the child on its own thread; a reaped one has no identifier. */
static gboolean
qemu_has_exited(GSubprocess *qemu)
{
    return g_subprocess_get_identifier(qemu) == NULL;
}

/* The qemu running @self's guest, or %NULL.  (transfer full) */
static GSubprocess *
qemu_find(ClawtVmComputer *self)
{
    GSubprocess *qemu;

    if (self->backend != CLAWT_VM_BACKEND_QEMU)
        return NULL;

    g_mutex_lock(&qemus_lock);
    qemu = qemus != NULL ? g_hash_table_lookup(qemus, self->domain) : NULL;

    if (qemu != NULL && qemu_has_exited(qemu)) {
        g_hash_table_remove(qemus, self->domain);
        qemu = NULL;
    }
    if (qemu != NULL)
        g_object_ref(qemu);
    g_mutex_unlock(&qemus_lock);

    return qemu;
}

static void
qemu_remember(ClawtVmComputer *self, GSubprocess *qemu)
{
    g_mutex_lock(&qemus_lock);
    if (qemus == NULL)
        qemus = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                      g_object_unref);
    g_hash_table_replace(qemus, g_strdup(self->domain), g_object_ref(qemu));
    g_mutex_unlock(&qemus_lock);
}

/* Waits until @deadline (monotonic) for @qemu to be gone. */
static gboolean
qemu_wait_gone(GSubprocess *qemu, gint64 deadline)
{
    while (!qemu_has_exited(qemu)) {
        if (g_get_monotonic_time() >= deadline)
            return FALSE;

        g_usleep(50 * 1000);
    }

    return TRUE;
}

/*
 * Ends qemu and waits until it has gone, because a stop that only sends
 * the signal is not a stop: the next start then runs a second qemu
 * against a disk and a forwarded port the first one still holds.
 */
static gboolean
qemu_stop(ClawtVmComputer *self, GSubprocess *qemu, GError **error)
{
    g_subprocess_send_signal(qemu, SIGTERM);

    if (!qemu_wait_gone(qemu, g_get_monotonic_time() +
                              SHUTDOWN_GRACE_SECONDS * G_USEC_PER_SEC)) {
        g_warning("vm %s: qemu ignored a shutdown for %d seconds, so it is "
                  "being killed", self->domain, SHUTDOWN_GRACE_SECONDS);
        g_subprocess_force_exit(qemu);

        if (!qemu_wait_gone(qemu, g_get_monotonic_time() +
                                  QEMU_KILL_SECONDS * G_USEC_PER_SEC)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION,
                        "qemu for %s could not be killed, so it still holds "
                        "the VM's disk", self->domain);
            return FALSE;
        }
    }

    return TRUE;
}

void
clawt_vm_computer_end_qemus(guint seconds)
{
    g_autoptr(GPtrArray) running = g_ptr_array_new_with_free_func(
        g_object_unref);
    gint64 deadline = g_get_monotonic_time() +
                      (gint64)seconds * G_USEC_PER_SEC;
    guint i;

    g_mutex_lock(&qemus_lock);
    if (qemus != NULL) {
        GHashTableIter iter;
        gpointer qemu;

        g_hash_table_iter_init(&iter, qemus);
        while (g_hash_table_iter_next(&iter, NULL, &qemu))
            g_ptr_array_add(running, g_object_ref(qemu));
        g_clear_pointer(&qemus, g_hash_table_unref);
    }
    g_mutex_unlock(&qemus_lock);

    /* All told first, so they flush their disks side by side. */
    for (i = 0; i < running->len; i++)
        g_subprocess_send_signal(g_ptr_array_index(running, i), SIGTERM);
    for (i = 0; i < running->len; i++) {
        GSubprocess *qemu = g_ptr_array_index(running, i);

        if (!qemu_wait_gone(qemu, deadline))
            g_subprocess_force_exit(qemu);
    }
}

/*
 * Waits for evidence that qemu is actually running.
 *
 * g_subprocess_newv() reports only that the exec happened, and qemu
 * rejects its own command line milliseconds later with the reason on a
 * stderr nobody reads.  Marking the computer RUNNING there is how a VM
 * that never started reported itself as up: the first symptom was SSH
 * refusing a connection to a port qemu had never bound.
 *
 * The QMP socket is the evidence, because qemu creates it as it starts
 * and it is there whether or not a port is being forwarded.  vm_start()
 * unlinks the last run's socket first, or that one would be the evidence;
 * and a qemu that has exited is not up whatever it left behind.
 */
static gboolean
qemu_came_up(ClawtVmComputer *self, GSubprocess *qemu, GError **error)
{
    g_autofree gchar *failure = NULL;
    guint attempt;

    for (attempt = 0; attempt < 20; attempt++) {
        if (qemu_has_exited(qemu))
            break;

        if (g_file_test(self->qmp_socket, G_FILE_TEST_EXISTS))
            return TRUE;

        g_usleep(150 * 1000);
    }

    /*
     * Take qemu's own words for the error.  Anything this code invented
     * would be a guess at what qemu already said plainly.
     */
    g_subprocess_force_exit(qemu);
    g_subprocess_communicate_utf8(qemu, NULL, NULL, NULL, &failure,
                                  NULL);

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION,
                "qemu did not start: %s",
                (failure != NULL && *g_strstrip(failure) != '\0')
                    ? failure : "it exited without saying why");

    return FALSE;
}

/*
 * A share the domain does not carry, on a guest we are not going to
 * rebuild.
 *
 * A running domain's definition is left alone -- rebuilding a live
 * guest's overlay destroyed one once -- so a mount added to an agent
 * after its VM was built never reaches it. There is no quiet failure
 * afterwards either: the tag simply is not there, the guest has no fstab
 * entry for it, and the agent looks for a directory that does not exist
 * and reports the whole feature missing.
 *
 * Said rather than fixed, because fixing it means rebuilding the guest:
 * a hot-plugged filesystem gives the guest a tag and nothing else, and
 * the fstab that would mount it is written by cloud-init at first boot.
 */
static void
warn_about_stale_shares(ClawtVmComputer *self)
{
    g_autofree gchar *xml = libvirt_domain_xml(self);
    GPtrArray *mounts;
    guint missing = 0;
    guint i;

    if (xml == NULL)
        return;

    mounts = clawt_computer_get_mounts(CLAWT_COMPUTER(self));

    for (i = 0; mounts != NULL && i < mounts->len; i++) {
        ClawtMount *mount = g_ptr_array_index(mounts, i);
        const gchar *target = clawt_mount_get_target(mount);
        g_autofree gchar *tag = NULL;

        if (target == NULL)
            continue;

        /*
         * Matched on the tag rather than on the path, because the tag is
         * what the domain carries -- clawt_mount_tag() is the one
         * spelling of it, and comparing paths here would be a second.
         */
        tag = clawt_mount_tag(target);

        if (tag != NULL && strstr(xml, tag) != NULL)
            continue;

        g_warning("vm %s: the share at %s is configured and this guest "
                  "does not have it. A running domain keeps the devices "
                  "it was defined with; stop the agent and run "
                  "`clawtilla computer rebuild %s` to give it one.",
                  self->domain, target,
                  clawt_computer_get_agent_id(CLAWT_COMPUTER(self)));
        missing++;
    }

    if (missing > 0)
        g_message("vm %s: %u share%s missing until it is rebuilt",
                  self->domain, missing, missing == 1 ? "" : "s");
}

static gboolean
vm_provision(ClawtComputer *computer, GError **error)
{
    ClawtVmComputer *self = CLAWT_VM_COMPUTER(computer);

    clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_PROVISIONING,
                             NULL);

    /*
     * The domain XML shares every computer mount as virtiofs.  A mount
     * of the runtime directory would put daemon.sock and every agent
     * socket in the guest, and a mount of the display directory would
     * put every desktop's VNC password there.  Refused before the
     * domain is defined.
     */
    if (!clawt_mount_list_check_sockets(clawt_computer_get_mounts(computer),
                                        NULL, error)) {
        clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_ERROR,
                                 (error != NULL && *error != NULL)
                                 ? (*error)->message : NULL);
        return FALSE;
    }

    /*
     * Refused here rather than defined and left to fail.
     *
     * Without an image the domain XML carries no disk at all, so the VM
     * defines, starts, boots nothing, and shows a black console -- while
     * SSH to it answers "connection reset" because the port forward
     * reaches a guest with no sshd. Three symptoms, one missing setting,
     * and nothing anywhere connecting them.
     */
    if (self->image == NULL) {
        g_set_error_literal(error, CLAWT_ERROR,
                            CLAWT_ERROR_COMPUTER_PROVISION,
                            "this VM has no disk image, so there would be "
                            "nothing for it to boot. Set computer.vm.image "
                            "to a qcow2 -- `clawtilla image vm get "
                            "fedora-45` fetches one, or pick one under "
                            "Settings in the GTK client.");
        clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_ERROR,
                                 (error != NULL && *error != NULL)
                                 ? (*error)->message : NULL);
        return FALSE;
    }

    /*
     * A running guest's disk is not ours to touch.
     *
     * Restarting the daemon re-provisions every agent, and a libvirt
     * domain outlives the daemon -- so this runs routinely against a VM
     * that is up. Rebuilding its overlay or its seed underneath it is at
     * best pointless and at worst destroys the guest, which is exactly
     * what happened. The address still gets worked out, because that is
     * read from a file and is how commands reach the thing.
     *
     * A qemu guest outlives the object that started it in the same way.
     */
    {
        g_autofree gchar *running =
            self->backend == CLAWT_VM_BACKEND_LIBVIRT
                ? libvirt_domain_state(self) : NULL;
        g_autoptr(GSubprocess) qemu = qemu_find(self);

        /*
         * Up in any state, not only "running": a paused guest holds its
         * overlay open just the same (VENTURE #129).
         */
        if (qemu != NULL || libvirt_state_is_active(running)) {
            if (self->ssh_host == NULL && !ensure_ssh_route(self, error)) {
                clawt_computer_set_state(computer,
                                         CLAWT_COMPUTER_STATE_ERROR,
                                         (error != NULL && *error != NULL)
                                         ? (*error)->message : NULL);
                return FALSE;
            }

            /*
             * The key as well as the address.  Both are read from files
             * and neither touches the guest, and without the key the ssh
             * command is built with no -i at all -- so every exec against
             * a VM that outlived its daemon came back "Permission denied
             * (publickey)" for a key sitting in the state directory that
             * worked by hand.
             */
            if (!ensure_ssh_key(self, error)) {
                clawt_computer_set_state(computer,
                                         CLAWT_COMPUTER_STATE_ERROR,
                                         (error != NULL && *error != NULL)
                                         ? (*error)->message : NULL);
                return FALSE;
            }

            if (qemu == NULL)
                warn_about_stale_shares(self);

            clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_RUNNING,
                                     NULL);
            return TRUE;
        }
    }

    if (!ensure_overlay(self, error) ||
        !ensure_cloud_init(self, error)) {
        clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_ERROR,
                                 (error != NULL && *error != NULL)
                                 ? (*error)->message : NULL);
        return FALSE;
    }

    /*
     * An address in the config means the user has their own route to the
     * guest -- a bridge, a real network, a VM that already existed -- and
     * clawtilla has no business forwarding a port alongside it.
     */
    if (self->ssh_host == NULL && !ensure_ssh_route(self, error)) {
        clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_ERROR,
                                 (error != NULL && *error != NULL)
                                 ? (*error)->message : NULL);
        return FALSE;
    }

    if (self->backend == CLAWT_VM_BACKEND_LIBVIRT) {
        g_autoptr(GHashTable) extra = NULL;
        g_autofree gchar *xml = NULL;

        if (self->bridge == NULL && self->libvirt_func == NULL) {
            g_set_error_literal(error, CLAWT_ERROR,
                                CLAWT_ERROR_COMPUTER_PROVISION,
                                "the libvirt backend needs podomation's "
                                "vm_virtmanager module");
            return FALSE;
        }

        /*
         * Asked before the XML is built, because the answer goes into it.
         */
        if (self->uuid == NULL)
            self->uuid = libvirt_domain_uuid(self);

        xml = clawt_vm_computer_build_domain_xml(self);

        extra = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
        g_hash_table_insert(extra, g_strdup("xml"), g_strdup(xml));

        if (!libvirt_call(self, "define_xml", extra, error)) {
            clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_ERROR,
                                     (error != NULL && *error != NULL)
                                     ? (*error)->message : NULL);
            return FALSE;
        }
    }

    clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_STOPPED, NULL);

    return TRUE;
}

/*
 * Whether there is a guest, as opposed to a remembered one.
 *
 * The state this object carries is a belief about something another
 * program owns.  A libvirt domain can be deleted in virt-manager, and a
 * qcow2 can be deleted with rm, neither of which tells clawtilla
 * anything -- so a stop followed by a start would find the state
 * STOPPED, skip provisioning on the strength of it, and then ask libvirt
 * to start a domain that is not there.
 *
 * Restarting the whole daemon happened to recover, because a freshly
 * built computer starts out ABSENT and provisions. Restarting just the
 * agent did not, which is a difference nobody should have to know about.
 */
static gboolean
vm_guest_exists(ClawtVmComputer *self)
{
    if (self->backend == CLAWT_VM_BACKEND_LIBVIRT)
        return libvirt_has_domain(self, NULL);

    /*
     * For the qemu backend the overlay *is* the guest: there is no
     * hypervisor holding a definition, so a missing disk is a missing
     * machine.
     */
    return self->overlay != NULL &&
           g_file_test(self->overlay, G_FILE_TEST_EXISTS);
}

/*
 * Defines @xml as the domain's persistent definition.  Shared by the
 * password step and its rollback, which define the same way.
 */
static gboolean
libvirt_define(ClawtVmComputer  *self,
               const gchar      *xml,
               GError          **error)
{
    g_autoptr(GHashTable) extra = g_hash_table_new_full(g_str_hash,
                                                        g_str_equal,
                                                        g_free, g_free);

    g_hash_table_insert(extra, g_strdup("xml"), g_strdup(xml));

    return libvirt_call(self, "define_xml", extra, error);
}

/*
 * A create that failed after the definition was given a fresh password:
 * puts back the password the definition had, so the next start -- or one
 * by hand in virt-manager -- is not given a secret nobody kept.
 *
 * The definition libvirt dumps hides passwd, so "what it had" is what
 * clawtilla last gave it.  With nothing kept there is nothing to put back,
 * and the fresh password is left in the definition: a console nobody
 * knows the password to is closed, and the next start replaces it.
 */
static void
vnc_restore_definition(ClawtVmComputer *self,
                       const gchar     *inactive)
{
    g_autofree gchar *kept = clawt_vm_computer_dup_vnc_password(self);
    g_autofree gchar *restored = NULL;
    g_autoptr(GError) error = NULL;

    /*
     * What this daemon last defined or adopted first -- provisioning
     * defines with the computer's password and does not keep it on disk
     * -- and what was kept for a daemon restarted since, after.
     */
    if (kept == NULL) {
        g_autofree gchar *path = vnc_password_path(self);

        kept = clawt_vnc_password_load(path);
    }

    if (kept == NULL)
        return;

    restored = clawt_vm_domain_xml_set_vnc_password(inactive, kept);

    if (restored != NULL && !libvirt_define(self, restored, &error))
        g_warning("vm %s: the definition keeps a VNC password nobody "
                  "holds after a failed start (%s); the next start "
                  "replaces it", self->domain, error->message);

    wipe_secret(&restored);
    wipe_secret(&kept);
}

/*
 * The prefix of every snapshot clawtilla takes when a guest starts.  A
 * name with it and a generated id after it is a session snapshot, ours to
 * prune; anything else was made by somebody else and is left alone.
 */
#define VM_SESSION_SNAPSHOT_PREFIX "session"

/* Whether @name is a start snapshot clawtilla named, not one by hand. */
static gboolean
session_snapshot_name(const gchar *name)
{
    return name != NULL &&
           g_str_has_prefix(name, VM_SESSION_SNAPSHOT_PREFIX "-") &&
           clawt_id_get_time_ms(name) >= 0;
}

/* Oldest first: by the time in the generated id, then by name. */
static gint
session_snapshot_compare(gconstpointer a,
                         gconstpointer b)
{
    const gchar *left = *(const gchar *const *)a;
    const gchar *right = *(const gchar *const *)b;
    gint64 left_ms = clawt_id_get_time_ms(left);
    gint64 right_ms = clawt_id_get_time_ms(right);

    if (left_ms != right_ms)
        return (left_ms < right_ms) ? -1 : 1;

    return strcmp(left, right);
}

/*
 * Deletes the session snapshots beyond the newest snapshot_keep (VENTURE
 * #893).  An internal snapshot holds on to every cluster the guest has
 * rewritten since, inside the qcow2, so one per boot grows the disk
 * without bound and nothing else ever removes them.
 *
 * Best-effort, like the snapshot itself: a list that cannot be read or a
 * delete that is refused is a warning, never a failed start.  One that
 * libvirt cannot delete -- an external snapshot from before 0.97.0 on an
 * older libvirt -- is reported each time; docs/computers.org says how to
 * recognise and remove those by hand.
 */
static void
vm_prune_session_snapshots(ClawtVmComputer *self)
{
    g_autoptr(GHashTable) params = NULL;
    g_autoptr(GHashTable) result = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonParser) parser = NULL;
    g_autoptr(GPtrArray) sessions = NULL;
    const gchar *listing;
    JsonNode *root;
    JsonArray *array;
    guint i;

    if (self->snapshot_keep == 0)
        return;

    params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    g_hash_table_insert(params, g_strdup("domain"), g_strdup(self->domain));

    result = libvirt_invoke(self, "list_snapshots", params, &error);

    if (result == NULL) {
        g_warning("vm %s: could not list its snapshots to remove old "
                  "session ones: %s", self->domain, error->message);
        return;
    }

    listing = g_hash_table_lookup(result, "snapshots");
    parser = json_parser_new();

    if (listing == NULL ||
        !json_parser_load_from_data(parser, listing, -1, NULL) ||
        (root = json_parser_get_root(parser)) == NULL ||
        json_node_get_node_type(root) != JSON_NODE_ARRAY) {
        g_warning("vm %s: libvirt's snapshot list could not be read, so "
                  "no old session snapshot was removed", self->domain);
        return;
    }

    array = json_node_get_array(root);
    sessions = g_ptr_array_new();

    for (i = 0; i < json_array_get_length(array); i++) {
        JsonNode *element = json_array_get_element(array, i);
        const gchar *name;

        if (!JSON_NODE_HOLDS_VALUE(element) ||
            json_node_get_value_type(element) != G_TYPE_STRING)
            continue;

        name = json_node_get_string(element);

        if (session_snapshot_name(name))
            g_ptr_array_add(sessions, (gpointer)name);
    }

    if (sessions->len <= self->snapshot_keep)
        return;

    g_ptr_array_sort(sessions, session_snapshot_compare);

    for (i = 0; i < sessions->len - self->snapshot_keep; i++) {
        const gchar *name = g_ptr_array_index(sessions, i);
        g_autoptr(GHashTable) extra = NULL;
        g_autoptr(GError) delete_error = NULL;

        extra = g_hash_table_new_full(g_str_hash, g_str_equal,
                                      g_free, g_free);
        g_hash_table_insert(extra, g_strdup("name"), g_strdup(name));

        if (!libvirt_call(self, "delete_snapshot", extra, &delete_error))
            g_warning("vm %s: could not remove the old session snapshot "
                      "%s: %s", self->domain, name, delete_error->message);
    }
}

/*
 * Takes the start snapshot of a guest that is shut off and about to be
 * booted, then prunes the old ones.
 *
 * Taken before the boot and not after it (VENTURE #893).  On a running
 * domain podomation's create_snapshot used to make an external,
 * disk-only snapshot -- a new overlay file beside the disk per boot,
 * with the domain switched onto it -- and from podomation 1.2.0 makes an
 * internal checkpoint of disks *and memory*, which QEMU refuses for a
 * guest with a virtiofs share, which is every guest with a mount.  On a
 * shut-off domain it is an internal snapshot of the disks inside the
 * qcow2: no new file, no memory, nothing a share can refuse, and
 * reverting to it is exactly "the guest as it was when this session
 * began".
 *
 * include_memory is named true, which on a shut-off domain only chooses
 * the internal kind -- there is no memory to include.  Left out, the
 * podomation before 1.2.0 that clawtilla may be built against reads it
 * as false and makes the external, disk-only snapshot this replaces.
 * Never false: that asks for an external overlay by name.
 *
 * A snapshot that fails is not a reason to refuse to start: the VM is
 * still useful, the person loses the ability to roll back, and is told
 * so.
 */
static void
vm_take_start_snapshot(ClawtVmComputer *self)
{
    g_autoptr(GHashTable) extra = NULL;
    g_autoptr(GError) error = NULL;

    extra = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    g_hash_table_insert(extra, g_strdup("name"),
                        clawt_generate_id(VM_SESSION_SNAPSHOT_PREFIX));
    g_hash_table_insert(extra, g_strdup("include_memory"), g_strdup("true"));

    if (!libvirt_call(self, "create_snapshot", extra, &error)) {
        g_warning("vm %s: could not take a start snapshot: %s",
                  self->domain, error->message);
        return;
    }

    vm_prune_session_snapshots(self);
}

/*
 * Undoes move_taken_forward() for a start that got no further than the
 * definition, which still has @old_port in it.  Always FALSE, for the
 * return it is called from.
 */
static gboolean
forward_put_back(ClawtVmComputer *self, guint old_port)
{
    g_autoptr(GError) error = NULL;

    if (old_port > 0 && !record_ssh_port(self, old_port, &error))
        g_warning("vm %s: %s", self->domain, error->message);

    return FALSE;
}

/*
 * Starts the libvirt guest, whatever state it is in -- and only a guest
 * that is really off is created, with a fresh VNC password.
 *
 * Asked of libvirt and not assumed from this object's state, because a
 * domain outlives the daemon and can be paused or resumed with virsh
 * behind its back:
 *
 *   - running, blocked: up already.  Asking libvirt to start it again
 *     fails with "Domain is already active", which once failed the whole
 *     agent.  It keeps the password it was created with.
 *   - paused, pmsuspended: up with its CPUs stopped.  Resumed, not
 *     created, and it too keeps its password.  This branch used to fall
 *     through to the create below, which wrote a new password to disk
 *     and into the definition, then had the start refused -- the guest
 *     stayed paused and computer.viewer handed out a password its VNC
 *     server had never heard of (VENTURE #129).
 *   - shutoff: created, with a password made for this boot.
 *   - anything else up (shutting down, crashed and preserved, a state
 *     this build does not know): refused.  It cannot be created and
 *     must not be given a password it will not be using.
 *
 * The fresh password is committed -- kept on disk, handed to the viewer
 * -- only once libvirt has created the guest with it.  Before that it
 * waits in a staged file, and a define or a create that fails takes it
 * back out and restores the definition's previous one.
 *
 * Only a guest this call boots gets the start snapshot, taken while it is
 * still off (vm_take_start_snapshot()).  One found running or resumed is
 * not a new session and gets none.
 */
static gboolean
vm_libvirt_start(ClawtVmComputer  *self,
                 GError          **error)
{
    g_autofree gchar *state = libvirt_domain_state(self);
    g_autofree gchar *inactive = NULL;
    g_autofree gchar *password = NULL;
    g_autofree gchar *moved = NULL;
    g_autoptr(GError) port_error = NULL;
    gchar *passworded;
    guint old_port;

    if (libvirt_state_is_running(state)) {
        vnc_adopt(self);
        return TRUE;
    }

    if (libvirt_state_is_held(state)) {
        /*
         * Adopted before the resume, and whether or not it works: the
         * VNC server is up either way and still wants the password it
         * was created with.
         */
        vnc_adopt(self);

        g_message("vm %s: found %s; resuming it", self->domain, state);

        if (!libvirt_call(self, "resume", NULL, error)) {
            g_prefix_error(error, "%s is %s and could not be resumed: ",
                           self->domain, state);
            return FALSE;
        }

        return TRUE;
    }

    if (libvirt_state_is_active(state)) {
        vnc_adopt(self);
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION,
                    "%s is %s, which can be neither resumed nor started; "
                    "start it again once libvirt reports it shut off",
                    self->domain, state);
        return FALSE;
    }

    /*
     * From here the guest is off -- or libvirt could not say, which the
     * definition read below finds out.  A fresh password for this boot
     * (VENTURE #86) goes into the definition libvirt already holds
     * rather than one rebuilt from this object: a daemon that did not
     * provision the guest in this run does not know its overlay, and a
     * rebuilt definition would point the guest at the base image.  Only
     * the graphics element's passwd changes.
     */
    vnc_forget_uri(self);

    inactive = libvirt_domain_xml_full(self, TRUE);

    if (inactive == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION,
                    "could not read the definition of %s from libvirt to "
                    "give its VNC console a password", self->domain);
        return FALSE;
    }

    /*
     * The same definition with the forward moved, when the port in it is
     * taken; what is put back after a failed create then has it too.
     */
    old_port = move_taken_forward(self, &port_error);

    if (port_error != NULL) {
        g_propagate_prefixed_error(error, g_steal_pointer(&port_error),
                                   "moving the guest's ssh port: ");
        return FALSE;
    }

    if (old_port > 0) {
        moved = xml_with_forward(self, inactive, old_port);

        if (moved != NULL) {
            g_free(inactive);
            inactive = g_strdup(moved);
        }
    }

    passworded = clawt_vm_computer_prepare_vnc(self, inactive, &password,
                                               error);

    if (passworded == NULL)
        return forward_put_back(self, old_port);

    if (password != NULL && !vnc_stage(self, password, error)) {
        wipe_secret(&passworded);
        wipe_secret(&password);
        return forward_put_back(self, old_port);
    }

    if (password != NULL || moved != NULL) {
        gboolean defined = libvirt_define(self, passworded, error);

        wipe_secret(&passworded);

        if (!defined) {
            if (password != NULL)
                vnc_unstage(self);
            wipe_secret(&password);
            return forward_put_back(self, old_port);
        }
    } else {
        wipe_secret(&passworded);
    }

    /*
     * The one moment the guest is defined, off, and about to be booted by
     * this call -- so the start snapshot is a disk-only one inside the
     * qcow2 rather than an overlay or a memory checkpoint.
     */
    if (self->snapshot_on_start)
        vm_take_start_snapshot(self);

    if (!libvirt_call(self, "start", NULL, error)) {
        if (password != NULL) {
            vnc_unstage(self);
            vnc_restore_definition(self, inactive);
            wipe_secret(&password);
        }
        return FALSE;
    }

    vnc_commit(self, &password);

    return TRUE;
}

static gboolean
vm_start_guest(ClawtVmComputer *self, GError **error)
{
    ClawtComputer *computer = CLAWT_COMPUTER(self);

    if (self->backend == CLAWT_VM_BACKEND_QEMU) {
        g_autoptr(GSubprocess) running = qemu_find(self);
        gboolean believed = clawt_computer_get_state(computer) ==
                            CLAWT_COMPUTER_STATE_RUNNING;

        /*
         * Two qemus writing one qcow2 corrupts it, so the guest that is up
         * is the answer, whichever object started it: provisioning works
         * out how to reach it and leaves its disk alone.
         */
        if (running != NULL && !believed)
            return clawt_computer_provision(computer, error);

        /*
         * A guest that shut itself down, a qemu that crashed, or one
         * another object stopped leaves the state saying RUNNING;
         * believing it made every later start a success that started
         * nothing.
         */
        if (running == NULL && believed) {
            g_message("vm %s: its qemu has exited; starting it again",
                      self->domain);
            clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_STOPPED,
                                     NULL);
        }

        if (running == NULL && !qemu_check_no_stray(self, error)) {
            clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_ERROR,
                                     (error != NULL && *error != NULL)
                                     ? (*error)->message : NULL);
            return FALSE;
        }
    }

    if (clawt_computer_get_state(computer) == CLAWT_COMPUTER_STATE_RUNNING)
        return TRUE;

    /*
     * Asked rather than assumed.  Provisioning is idempotent -- it
     * adopts an existing domain's UUID and leaves a good overlay alone --
     * so the cost of checking is one `list_domains`, and the cost of not
     * checking is an agent that cannot be started again without
     * restarting the daemon.
     */
    if (clawt_computer_get_state(computer) == CLAWT_COMPUTER_STATE_ABSENT ||
        !vm_guest_exists(self)) {
        if (clawt_computer_get_state(computer) != CLAWT_COMPUTER_STATE_ABSENT)
            g_message("vm %s: it is not there any more; building it again",
                      self->domain);

        if (!clawt_computer_provision(computer, error))
            return FALSE;
    }

    clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_STARTING, NULL);

    if (self->backend == CLAWT_VM_BACKEND_LIBVIRT) {
        if (!vm_libvirt_start(self, error)) {
            clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_ERROR,
                                     (error != NULL && *error != NULL)
                                     ? (*error)->message : NULL);
            return FALSE;
        }
    } else {
        g_auto(GStrv) argv = NULL;
        g_autofree gchar *socket_dir = NULL;
        g_autoptr(GSubprocess) qemu = NULL;
        g_autoptr(GError) port_error = NULL;

        g_free(self->qmp_socket);
        self->qmp_socket = qemu_socket_path(self);
        socket_dir = g_path_get_dirname(self->qmp_socket);
        if (!clawt_ensure_dir(socket_dir, 0700, error))
            return FALSE;

        /*
         * sockaddr_un.sun_path is 108 bytes and qemu refuses a longer one
         * outright -- so the whole VM fails to start, and the message
         * names a socket nobody asked for rather than the VM.
         */
        if (!clawt_check_socket_path(self->qmp_socket, error)) {
            g_prefix_error(error, "the VM's QMP socket: ");
            clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_ERROR,
                                     (error != NULL && *error != NULL)
                                     ? (*error)->message : NULL);
            return FALSE;
        }

        /* No guest of ours is running here, so the port can be asked for. */
        move_taken_forward(self, &port_error);

        if (port_error != NULL) {
            g_propagate_prefixed_error(error, g_steal_pointer(&port_error),
                                       "moving the guest's ssh port: ");
            clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_ERROR,
                                     (error != NULL && *error != NULL)
                                     ? (*error)->message : NULL);
            return FALSE;
        }

        argv = clawt_vm_computer_build_qemu_argv(self, self->qmp_socket);

        /* The last run's; qemu makes its own, and only that one counts. */
        g_unlink(self->qmp_socket);

        qemu = g_subprocess_newv((const gchar * const *)argv,
                                 G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
                                 G_SUBPROCESS_FLAGS_STDERR_PIPE,
                                 error);
        if (qemu != NULL)
            qemu_remember(self, qemu);
        if (qemu == NULL || !qemu_came_up(self, qemu, error)) {
            clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_ERROR,
                                     (error != NULL && *error != NULL)
                                     ? (*error)->message : NULL);
            return FALSE;
        }
    }

    clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_RUNNING, NULL);

    return TRUE;
}

static gboolean
vm_start(ClawtComputer *computer, GError **error)
{
    ClawtVmComputer *self = CLAWT_VM_COMPUTER(computer);
    gboolean ok;

    if (self->backend != CLAWT_VM_BACKEND_QEMU)
        return vm_start_guest(self, error);

    g_mutex_lock(&qemu_start_lock);
    ok = vm_start_guest(self, error);
    g_mutex_unlock(&qemu_start_lock);

    return ok;
}

/*
 * Takes a libvirt guest found in @state down.
 *
 * Every state but "shutoff" is a guest that is up, and stop used to test
 * for exactly "running" -- so a paused guest was reported stopped and
 * left with its QEMU and its VNC server running (VENTURE #129).
 *
 *   - running, blocked: asked to shut down, then given a grace period.
 *   - paused: resumed first, because an ACPI shutdown is a button press
 *     and a guest with its CPUs stopped has nothing running to hear it.
 *     Resuming gives it the chance to flush its filesystems.
 *   - pmsuspended, or paused and the resume refused: powered off.
 *   - shutting down already: given the grace period.
 *   - anything else up (crashed and preserved, a state this build does
 *     not know): powered off.
 *
 * Whatever the grace period ends with still up is powered off.
 */
static gboolean
vm_libvirt_stop(ClawtVmComputer  *self,
                const gchar      *state,
                GError          **error)
{
    gboolean gentle = libvirt_state_is_running(state);
    gboolean grace = gentle || g_strcmp0(state, "shutdown") == 0;
    g_autofree gchar *final_state = NULL;
    guint waited;

    /* Already down, or never defined: nothing to ask of libvirt. */
    if (!libvirt_state_is_active(state))
        return TRUE;

    if (g_strcmp0(state, "paused") == 0) {
        g_autoptr(GError) resume_error = NULL;

        if (libvirt_call(self, "resume", NULL, &resume_error)) {
            gentle = TRUE;
            grace = TRUE;
        } else {
            g_message("vm %s: paused, and it could not be resumed to shut "
                      "down cleanly (%s); powering it off", self->domain,
                      resume_error->message);
        }
    }

    /*
     * shutdown rather than destroy: the guest gets to flush its
     * filesystems.  A VM pulled out from under a running write is how a
     * disk image becomes unbootable.
     */
    if (gentle && !libvirt_call(self, "shutdown", NULL, error))
        return FALSE;

    /*
     * Shutdown is a request, and only a guest that is listening answers
     * it.  One that has hung, or never booted -- a VM with no disk is
     * exactly that -- ignores it for ever, and the agent could then not
     * be stopped through clawtilla at all: the only way out was virsh
     * destroy by hand.
     *
     * So: wait, and pull the plug if it does not go. Pulling the plug is
     * what destroy is for, and a guest that never wrote anything has
     * nothing to lose by it.
     */
    for (waited = 0; grace && waited < SHUTDOWN_GRACE_SECONDS; waited++) {
        g_autofree gchar *state_now = NULL;

        g_usleep(G_USEC_PER_SEC);
        state_now = libvirt_domain_state(self);

        if (!libvirt_state_is_active(state_now))
            break;
    }

    final_state = libvirt_domain_state(self);

    if (libvirt_state_is_active(final_state)) {
        g_autoptr(GError) destroy_error = NULL;

        if (grace)
            g_warning("vm %s: it ignored a shutdown for %d seconds, so it "
                      "is being powered off. A guest that never booted -- "
                      "one with no disk image, say -- can never answer one.",
                      self->domain, SHUTDOWN_GRACE_SECONDS);
        else
            g_message("vm %s: %s, so it is being powered off",
                      self->domain, final_state);

        if (!libvirt_call(self, "destroy", NULL, &destroy_error)) {
            g_autofree gchar *after = libvirt_domain_state(self);

            /* It went down by itself in the meantime: that is a stop. */
            if (!libvirt_state_is_active(after))
                return TRUE;

            g_propagate_error(error, g_steal_pointer(&destroy_error));
            return FALSE;
        }
    }

    return TRUE;
}

static gboolean
vm_stop(ClawtComputer *computer, GError **error)
{
    ClawtVmComputer *self = CLAWT_VM_COMPUTER(computer);

    clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_STOPPING, NULL);
    vnc_forget_uri(self);

    if (self->backend == CLAWT_VM_BACKEND_LIBVIRT) {
        g_autofree gchar *state = NULL;
        gboolean known = FALSE;

        /*
         * Whether libvirt could be reached at all, before its answer is
         * read.  libvirt_domain_state() returns NULL both for a domain
         * that is not defined and for every way of failing to ask, and
         * taking the second as the first reported a guest that may well
         * have been running as cleanly stopped -- after which the next
         * start provisions over a live one.  A stop that fails is a
         * thing an operator can act on; a stop that lies is not.
         */
        libvirt_has_domain(self, &known);

        if (!known) {
            clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_ERROR,
                                     "libvirt could not be reached");
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION,
                        "libvirt could not be asked about the domain %s, so "
                        "whether it is still running is unknown. Check that "
                        "libvirtd is running and that %s is reachable.",
                        self->domain,
                        (self->uri != NULL) ? self->uri : "the session URI");
            return FALSE;
        }

        state = libvirt_domain_state(self);

        if (!vm_libvirt_stop(self, state, error)) {
            clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_ERROR,
                                     NULL);
            return FALSE;
        }
    } else {
        g_autoptr(GSubprocess) qemu = qemu_find(self);

        if (qemu != NULL ? !qemu_stop(self, qemu, error)
                         : !qemu_check_no_stray(self, error)) {
            clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_ERROR,
                                     (error != NULL && *error != NULL)
                                     ? (*error)->message : NULL);
            return FALSE;
        }
    }

    clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_STOPPED, NULL);

    return TRUE;
}

/*
 * Builds the ssh command line that runs @command_argv in the guest.
 *
 * Separated out because it is the part that was wrong: nothing ever set an
 * address, every exec failed, and there was no pure function to notice it
 * in.
 */
GStrv
clawt_vm_computer_build_ssh_argv(ClawtVmComputer     *self,
                                 const gchar * const *command_argv,
                                 const gchar         *working_dir,
                                 guint                timeout_seconds)
{
    g_autoptr(GString) command = NULL;
    gsize i;

    g_return_val_if_fail(CLAWT_IS_VM_COMPUTER(self), NULL);
    g_return_val_if_fail(command_argv != NULL, NULL);

    if (self->ssh_host == NULL)
        return NULL;

    command = g_string_new(NULL);

    if (working_dir != NULL) {
        g_autofree gchar *quoted = g_shell_quote(working_dir);

        g_string_append_printf(command, "cd %s && ", quoted);
    }

    for (i = 0; command_argv[i] != NULL; i++) {
        g_autofree gchar *quoted = g_shell_quote(command_argv[i]);

        if (i > 0)
            g_string_append_c(command, ' ');
        g_string_append(command, quoted);
    }

    return build_ssh_argv_as(self, self->ssh_user, command->str,
                             timeout_seconds, FALSE);
}

/*
 * The argv that reaches the guest's MCP server.
 *
 * A separate login from the one commands run as, and it has to be: the
 * server talks to GNOME Shell over the session bus of whoever is logged
 * in at the screen, and root -- the default ssh_user -- is by definition
 * not that account, because GDM will not log root in.
 *
 * The remote command is one bare word.  Everything that has to be worked
 * out inside the guest is worked out by the launcher installed there,
 * rather than being threaded through argv quoting here, ssh's own
 * re-parsing and a remote shell.
 */
GStrv
clawt_vm_computer_build_desktop_argv(ClawtVmComputer *self)
{
    const gchar *session_user;

    g_return_val_if_fail(CLAWT_IS_VM_COMPUTER(self), NULL);

    if (self->desktop == NULL || self->ssh_host == NULL)
        return NULL;

    session_user = clawt_guest_desktop_get_session_user(self->desktop);

    /*
     * No timeout at all on the session itself.  This is a stdio pipe an
     * MCP client holds open for as long as the agent runs, so a
     * ConnectTimeout is the only bound that makes sense -- and that one
     * is set inside, because a VM that is not up should fail rather than
     * leave the client waiting on a pipe nothing will ever write to.
     */
    return build_ssh_argv_as(self, session_user,
                             CLAWT_GUEST_DESKTOP_LAUNCHER, 0, TRUE);
}


/* ── Watching the guest's screen ─────────────────────────────────── */

/*
 * The command that runs @tail inside the guest's graphical session.
 *
 * Three things have to line up and each of them has cost a session
 * before: the login has to be the account GDM logged in, not
 * `ssh_user` -- which defaults to root, which GDM refuses; the session
 * bus address has to be worked out inside the guest, because ssh
 * arrives without one; and the command has to survive ssh's own
 * re-parse, which is why every word is quoted before it goes.
 */
static GStrv
vm_session_ssh_argv(ClawtVmComputer *self, GStrv tail, guint timeout_seconds)
{
    g_auto(GStrv) wrapped = NULL;
    g_autoptr(GString) command = NULL;
    gsize i;

    if (self->desktop == NULL || self->ssh_host == NULL || tail == NULL)
        return NULL;

    wrapped = clawt_screen_in_session_argv((const gchar * const *)tail);
    command = g_string_new(NULL);

    for (i = 0; wrapped[i] != NULL; i++) {
        g_autofree gchar *quoted = g_shell_quote(wrapped[i]);

        if (i > 0)
            g_string_append_c(command, ' ');

        g_string_append(command, quoted);
    }

    return build_ssh_argv_as(self,
                             clawt_guest_desktop_get_session_user(
                                 self->desktop),
                             command->str, timeout_seconds, FALSE);
}

/*
 * Runs a command in the guest's session and hands back its stdout.
 */
static gchar *
vm_session_run(ClawtVmComputer *self, GStrv tail, GError **error)
{
    g_auto(GStrv) argv = vm_session_ssh_argv(self, tail, 10);
    g_autofree gchar *out = NULL;
    g_autofree gchar *err = NULL;
    gboolean truncated = FALSE;
    gint status = 0;

    if (argv == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                            "nothing reaches this VM's desktop yet: it may "
                            "not be running, or no port is forwarded to it");
        return NULL;
    }

    /*
     * A deadline for the whole command.  ssh's ConnectTimeout ends when
     * the connection is up, so a guest that hung after that held the
     * capture thread, and the agent's input behind it, for as long as it
     * stayed hung.
     */
    if (!clawt_exec_run_limited((const gchar * const *)argv, NULL, NULL,
                                VM_SESSION_OUTPUT_BYTES,
                                self->session_timeout, VM_EXEC_TERM_GRACE_SECONDS,
                                NULL, &status, &out, &err, &truncated,
                                error)) {
        g_prefix_error(error, "the guest's desktop did not answer: ");
        return NULL;
    }

    if (truncated && status == 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_EXEC,
                    "the guest's desktop sent more than %d MiB, which is "
                    "not a picture of a screen",
                    VM_SESSION_OUTPUT_BYTES / (1024 * 1024));
        return NULL;
    }

    if (status != 0) {
        /*
         * The guest's own words, not a summary.  A refusal from the
         * extension ("Automation is disabled") and a missing extension
         * ("no such interface") have completely different remedies, and
         * a message of our own would hide which of the two happened.
         */
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_EXEC,
                    "the guest's desktop refused: %s",
                    (err != NULL && *g_strstrip(err) != '\0')
                    ? err : "no reason given");
        return NULL;
    }

    return g_steal_pointer(&out);
}

gchar *
clawt_vm_computer_session_run(ClawtVmComputer *self, GStrv tail,
                              GError **error)
{
    g_return_val_if_fail(CLAWT_IS_VM_COMPUTER(self), NULL);

    return vm_session_run(self, tail, error);
}

GStrv
clawt_vm_root_script_argv(const gchar *ssh_user,
                          const gchar *script)
{
    GPtrArray *argv = g_ptr_array_new();

    g_return_val_if_fail(script != NULL, NULL);

    if (ssh_user != NULL && *ssh_user != '\0' &&
        g_strcmp0(ssh_user, "root") != 0) {
        g_ptr_array_add(argv, g_strdup("sudo"));
        g_ptr_array_add(argv, g_strdup("-n"));
    }
    g_ptr_array_add(argv, g_strdup("bash"));
    g_ptr_array_add(argv, g_strdup("-c"));
    g_ptr_array_add(argv, g_strdup(script));
    g_ptr_array_add(argv, NULL);

    return (GStrv)g_ptr_array_free(argv, FALSE);
}

/*
 * Runs one of those scripts in the guest and says, with the guest's own
 * words, when it failed -- both callers warned with "exited with code 1"
 * and never read the stderr they piped.
 */
static void
vm_run_root_script(ClawtVmComputer *self,
                   const gchar     *script,
                   guint            timeout_seconds,
                   const gchar     *what)
{
    g_auto(GStrv) argv = clawt_vm_root_script_argv(self->ssh_user, script);
    g_auto(GStrv) ssh_argv = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *errors = NULL;
    gint status = 0;

    ssh_argv = clawt_vm_computer_build_ssh_argv(
        self, (const gchar * const *)argv, NULL, timeout_seconds);

    if (ssh_argv == NULL)
        return;

    /* The connect timeout above is not a deadline; see vm_session_run(). */
    if (!clawt_exec_run((const gchar * const *)ssh_argv, NULL, NULL,
                        MAX(timeout_seconds, self->session_timeout),
                        VM_EXEC_TERM_GRACE_SECONDS, NULL, &status, NULL, &errors,
                        NULL, &error)) {
        g_warning("clawtilla: could not %s in %s: %s", what, self->domain,
                  error->message);
        return;
    }

    if (status != 0)
        g_warning("clawtilla: could not %s in %s (exit %d): %s", what,
                  self->domain, status,
                  (errors != NULL && *g_strstrip(errors) != '\0')
                      ? errors : "it said nothing");
}

/*
 * Makes the directory the compositor publishes frames into belong to the
 * account the compositor runs as.
 *
 * The frames used to be routed through the workspace share: a tmpfiles
 * rule linked the extension's own directory into it, so that the same
 * bytes were already on this machine and nothing had to be transferred.
 * It could not work, and the reason is written down two files away.  An
 * unprivileged libvirt session maps the *guest's root* to the host user,
 * and every other guest id into that user's subuid range -- so the
 * graphical session, which GDM will not let be root, is on the wrong
 * side of a share in both directions at once.  It could not enter the
 * workspace directory to write a frame (0700, and root's), and the one
 * frame that ever did land was written 0600 under a subuid this machine
 * cannot read.  The symptom was the guest refusing every grab with
 * `Permission denied` on a temporary file, which reads as the
 * compositor being broken.
 *
 * So the link is gone, the frames stay in the guest's own /tmp, and they
 * come back over the channel that asked for them.  A guest built before
 * that change still has the rule, and cloud-init reads its seed once --
 * so the rule and the link it recreates every boot are removed here.
 * clawtilla wrote that file, named it after itself, and no longer wants
 * it, which makes taking it back the same thing it already does with
 * `.mcp.json` entries for a revoked integration.
 *
 * Once per boot, on the capture thread: it is an SSH round trip, and the
 * daemon's main context is not where those happen.
 */
static void
vm_prepare_frame_dir(ClawtVmComputer *self)
{
    g_autofree gchar *script = NULL;
    g_autofree gchar *what = NULL;

    if (self->frames_prepared || self->desktop == NULL)
        return;

    /*
     * Marked done whatever happens.  A guest that never had the rule
     * needs nothing, and one that refuses would refuse again once a
     * second for as long as somebody watched -- the frame call itself
     * reports what is wrong with the frame.
     */
    self->frames_prepared = TRUE;

    script = clawt_guest_desktop_frame_dir_script(
        clawt_guest_desktop_get_session_user(self->desktop));

    if (script == NULL)
        return;

    what = g_strdup_printf("prepare %s", CLAWT_GUEST_SCREENSHOT_DIR);
    vm_run_root_script(self, script, 10, what);
}

/*
 * Delivers the update unit into a guest that predates it.
 *
 * cloud-init reads its seed once, so a guest built before
 * clawtilla-desktop-update.service existed can never receive it from
 * the seed -- and the guest that most needs it is exactly the old one.
 * Pushed over SSH at the first desktop use of each boot, the same way
 * the frame directory rule was taken back: clawtilla installed the
 * checkout, so keeping it current is clawtilla's.
 *
 * Once per boot, on the caller's worker thread -- both call sites are
 * SSH round trips already, and the daemon's main context is not where
 * those happen.  Marked done whatever happens: a push that failed has
 * said why, and retrying once a second for as long as somebody watches
 * a screen helps nobody.
 */
static void
vm_maintain_desktop(ClawtVmComputer *self)
{
    g_autofree gchar *script = NULL;

    if (self->desktop_maintained || self->desktop == NULL)
        return;

    self->desktop_maintained = TRUE;

    script = clawt_guest_desktop_maintain_script();
    vm_run_root_script(self, script, 30,
                       "deliver the desktop update unit (the guest stays on "
                       "the desktop code it was built with)");
}

static gboolean
vm_observe_start(ClawtObservable *observable, guint fps, GError **error)
{
    ClawtVmComputer *self = CLAWT_VM_COMPUTER(observable);

    (void)fps;

    if (self->desktop == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                            "this VM has no desktop in it; set "
                            "computer.desktop.enabled and rebuild the "
                            "computer, since the desktop is installed at "
                            "the guest's first boot");
        return FALSE;
    }

    if (self->ssh_host == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
                            "this VM is not running, so there is no screen "
                            "to watch yet");
        return FALSE;
    }

    /*
     * Nothing to reserve. The frames come out of the guest's own
     * compositor on demand, and holding something open between grabs
     * would be an SSH session kept alive for a panel somebody may have
     * closed.
     */
    return TRUE;
}

static GBytes *
vm_observe_frame(ClawtObservable  *observable,
                 const gchar      *if_changed_from,
                 gint64           *stamp_out,
                 gchar           **hash_out,
                 GError          **error)
{
    ClawtVmComputer *self = CLAWT_VM_COMPUTER(observable);
    g_auto(GStrv) tail = NULL;
    g_auto(GStrv) read_argv = NULL;
    g_autofree gchar *reply = NULL;
    g_autofree gchar *encoded = NULL;
    g_autoptr(GBytes) bytes = NULL;
    ClawtScreenFrameInfo info = { 0 };

    if (stamp_out != NULL)
        *stamp_out = 0;

    if (hash_out != NULL)
        *hash_out = NULL;

    vm_prepare_frame_dir(self);
    vm_maintain_desktop(self);

    tail = clawt_screen_gnome_frame_argv(CLAWT_SCREEN_FRAME_WIDTH, FALSE);
    reply = vm_session_run(self, tail, error);

    if (reply == NULL)
        return NULL;

    if (!clawt_screen_parse_gdbus_frame(reply, &info, error))
        return NULL;

    if (stamp_out != NULL)
        *stamp_out = info.stamp;

    /*
     * The hash decided this before anything was read.  That is the whole
     * point of ScreenshotFrame: an idle desktop is the ordinary state of
     * a machine being supervised, and re-reading an identical PNG once a
     * second over virtiofs is a cost paid for nothing.
     */
    if (if_changed_from != NULL && info.hash != NULL &&
        g_strcmp0(if_changed_from, info.hash) == 0) {
        if (hash_out != NULL)
            *hash_out = g_strdup(info.hash);

        clawt_screen_frame_info_clear(&info);

        return NULL;
    }

    /*
     * Read as the account that took it.  The frame is in the guest's own
     * /tmp, written 0600 by the session, and this is the one login that
     * can open it -- ssh_user is root, which could, but root is not the
     * account the compositor answers for and the two logins are not
     * interchangeable anywhere else in this file either.
     */
    read_argv = clawt_screen_read_file_argv(info.path);

    if (read_argv == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                            "the guest reported a frame without saying "
                            "where it wrote it");
        clawt_screen_frame_info_clear(&info);
        return NULL;
    }

    encoded = vm_session_run(self, read_argv, error);

    if (encoded == NULL) {
        clawt_screen_frame_info_clear(&info);
        return NULL;
    }

    bytes = clawt_screen_decode_frame(encoded, error);

    if (bytes == NULL) {
        clawt_screen_frame_info_clear(&info);
        return NULL;
    }

    if (hash_out != NULL)
        *hash_out = g_strdup(info.hash);

    clawt_screen_frame_info_clear(&info);

    return g_steal_pointer(&bytes);
}

static gboolean
vm_observe_can_input(ClawtObservable *observable)
{
    ClawtVmComputer *self = CLAWT_VM_COMPUTER(observable);

    return self->desktop != NULL && self->ssh_host != NULL;
}

static gboolean
vm_observe_send_input(ClawtObservable  *observable,
                      ClawtInputEvent  *event,
                      GError          **error)
{
    ClawtVmComputer *self = CLAWT_VM_COMPUTER(observable);
    g_auto(GStrv) tail = clawt_screen_gnome_input_argv(event);
    g_autofree gchar *reply = NULL;

    if (tail == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "there is nothing to send: a key or a string "
                            "was asked for and none was given");
        return FALSE;
    }

    /*
     * A click is a move and then a press, because MouseClick takes the
     * point itself -- so unlike gowl there is nothing to sequence here.
     */
    reply = vm_session_run(self, tail, error);

    return reply != NULL;
}

/*
 * The VNC address of a *running* domain.
 *
 * Read back from libvirt rather than remembered, because the domain XML
 * asks for `port='-1' autoport='yes'` -- libvirt picks the port when the
 * domain starts and there is nothing to know before then. A remembered
 * port would be last boot's, and pointing a viewer at it reaches either
 * nothing or somebody else's guest.
 *
 * NULL for a domain that is not running, and that is the important case:
 * offering an address for a VM that is off sends whoever clicks it to
 * debug their viewer.
 */
static gchar *
vm_observe_viewer_uri(ClawtObservable *observable)
{
    ClawtVmComputer *self = CLAWT_VM_COMPUTER(observable);
    g_autofree gchar *xml = NULL;
    gchar *uri = NULL;

    if (self->backend != CLAWT_VM_BACKEND_LIBVIRT)
        return NULL;

    xml = libvirt_domain_xml(self);

    if (xml != NULL)
        uri = clawt_vm_domain_xml_vnc_uri(xml);

    /*
     * Remembered for computer.viewer, so the daemon can answer it from
     * what was last seen rather than with a libvirt round trip on its
     * main context.
     */
    {
        g_autoptr(GMutexLocker) locker = g_mutex_locker_new(&self->vnc_lock);

        g_free(self->vnc_uri);
        self->vnc_uri = g_strdup(uri);
    }

    return uri;
}

/*
 * The guest's screen size, which clawtilla chose.
 *
 * `computer.vm.resolution` reaches the virtio GPU as its preferred mode
 * and GNOME takes the preferred mode when nothing says otherwise, so
 * this is the size by construction rather than by measurement -- there
 * is nothing to ask the guest, and asking would be a round trip to
 * confirm a number written into the domain XML on this side.
 */
static gboolean
vm_observe_geometry(ClawtObservable *observable, guint *width, guint *height)
{
    ClawtVmComputer *self = CLAWT_VM_COMPUTER(observable);

    if (self->width == 0 || self->height == 0)
        return FALSE;

    if (width != NULL)
        *width = self->width;

    if (height != NULL)
        *height = self->height;

    return TRUE;
}

/*
 * The guest session's focused window, asked inside that session the way
 * a frame is -- the extension's window list, as the account GDM logged
 * in.
 */
static gchar *
vm_observe_focused_title(ClawtObservable *observable, GError **error)
{
    ClawtVmComputer *self = CLAWT_VM_COMPUTER(observable);
    g_auto(GStrv) tail = clawt_screen_gnome_windows_argv();
    g_autofree gchar *reply = NULL;
    g_autofree gchar *json = NULL;
    gchar *title = NULL;

    reply = vm_session_run(self, tail, error);

    if (reply == NULL)
        return NULL;

    json = clawt_screen_parse_gdbus_string(reply);

    if (!clawt_screen_parse_focused_title(json, &title, error))
        return NULL;

    return title;
}

static void
vm_observable_init(ClawtObservableInterface *iface)
{
    iface->observe_start = vm_observe_start;
    iface->observe_frame = vm_observe_frame;
    iface->observe_can_input = vm_observe_can_input;
    iface->observe_send_input = vm_observe_send_input;
    iface->observe_viewer_uri = vm_observe_viewer_uri;
    iface->observe_geometry = vm_observe_geometry;
    iface->observe_focused_title = vm_observe_focused_title;
}

/*
 * Re-reads the recorded forward, so the next dial lands where the record
 * points.
 *
 * computer.rebuild destroys the guest and provisions a fresh one with a
 * fresh port, and it does that through an object of its own -- so the
 * object an agent's next start reuses still holds the port of a machine
 * that no longer exists.  On a live fleet the ssh-port file, the passt
 * command line and the domain XML all said 44187 while the daemon
 * dialled 38887: every layer reported healthy, and no command could
 * reach a guest that was up the whole time.
 *
 * A record that is missing or unreadable changes nothing.  The dial
 * against whatever the object last knew fails loudly on its own, and
 * inventing a port here would be worse -- ensure_ssh_forward() writes
 * the file precisely when it is the one choosing.
 */
static void
refresh_forwarded_port(ClawtVmComputer *self)
{
    guint recorded;

    /* The config named the route; the file is not the record here. */
    if (self->route_pinned)
        return;

    recorded = read_ssh_port(self);

    if (recorded == 0 || recorded == self->ssh_port)
        return;

    if (self->forward_port > 0)
        g_message("vm %s: the recorded ssh port moved from %u to %u -- the "
                  "machine was rebuilt underneath this daemon -- so that is "
                  "the one dialled", self->domain, self->ssh_port,
                  recorded);

    self->ssh_port = recorded;
    self->forward_port = recorded;
}

/*
 * Assembles the ssh command line.
 *
 * Shared by every caller because everything except the login, the
 * remote command and whether the pipe is long-lived is the same, and two
 * copies of the option list would drift.
 */
static GStrv
build_ssh_argv_as(ClawtVmComputer *self,
                  const gchar     *login,
                  const gchar     *command,
                  guint            timeout_seconds,
                  gboolean         interactive_stream)
{
    g_autofree gchar *state_dir = NULL;
    g_autofree gchar *known_hosts = NULL;
    GPtrArray *ssh_argv;

    refresh_forwarded_port(self);

    state_dir = vm_state_dir(self);
    known_hosts = g_build_filename(state_dir, "known_hosts", NULL);

    ssh_argv = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(ssh_argv, g_strdup("ssh"));
    g_ptr_array_add(ssh_argv, g_strdup("-o"));
    g_ptr_array_add(ssh_argv, g_strdup("BatchMode=yes"));
    g_ptr_array_add(ssh_argv, g_strdup("-o"));
    g_ptr_array_add(ssh_argv, g_strdup("StrictHostKeyChecking=accept-new"));

    /*
     * The agent's guests get a known_hosts of their own.  A VM rebuilt
     * from the same base image answers on the same address with a
     * different host key, and the user's own file would report that as an
     * attack and refuse to connect -- besides which, clawtilla has no
     * business writing into it.
     */
    g_ptr_array_add(ssh_argv, g_strdup("-o"));
    g_ptr_array_add(ssh_argv,
                    g_strdup_printf("UserKnownHostsFile=%s", known_hosts));

    if (self->ssh_port > 0) {
        g_ptr_array_add(ssh_argv, g_strdup("-p"));
        g_ptr_array_add(ssh_argv, g_strdup_printf("%u", self->ssh_port));
    }

    if (timeout_seconds > 0) {
        g_ptr_array_add(ssh_argv, g_strdup("-o"));
        g_ptr_array_add(ssh_argv,
                        g_strdup_printf("ConnectTimeout=%u",
                                        MIN(timeout_seconds, 30)));
    }

    if (interactive_stream) {
        /*
         * -T because this carries JSON-RPC frames rather than a session
         * for a person.  A pty would translate line endings and act on
         * control characters in the middle of a message, and the damage
         * would surface as a protocol error a long way from here.
         */
        g_ptr_array_add(ssh_argv, g_strdup("-T"));
        g_ptr_array_add(ssh_argv, g_strdup("-o"));
        g_ptr_array_add(ssh_argv, g_strdup("ConnectTimeout=10"));

        /*
         * A VM that goes away leaves the pipe open and silent otherwise,
         * and the client waits on it for ever.
         */
        g_ptr_array_add(ssh_argv, g_strdup("-o"));
        g_ptr_array_add(ssh_argv, g_strdup("ServerAliveInterval=30"));
        g_ptr_array_add(ssh_argv, g_strdup("-o"));
        g_ptr_array_add(ssh_argv, g_strdup("ServerAliveCountMax=3"));
    }

    if (self->ssh_key != NULL) {
        g_ptr_array_add(ssh_argv, g_strdup("-i"));
        g_ptr_array_add(ssh_argv, g_strdup(self->ssh_key));
    }

    g_ptr_array_add(ssh_argv,
                    g_strdup_printf("%s@%s",
                                    login != NULL ? login : "root",
                                    self->ssh_host));
    g_ptr_array_add(ssh_argv, g_strdup(command));
    g_ptr_array_add(ssh_argv, NULL);

    return (GStrv)g_ptr_array_free(ssh_argv, FALSE);
}

/*
 * Removes the guest and everything clawtilla made for it.
 *
 * Never called automatically -- an agent whose daemon restarted keeps its
 * VM. It runs when somebody asks for the computer to go, and then it has
 * to actually go: this vfunc did not exist at all, and because the base
 * class answered TRUE for a missing one, removing a VM agent reported the
 * computer as destroyed while the libvirt domain stayed defined and the
 * disk stayed on disk. The person then found it in virt-manager and had
 * to undefine it by hand.
 *
 * Everything here is best-effort and additive: a domain somebody already
 * removed, or a disk already deleted, is not a reason to refuse. What is
 * a reason to refuse is being unable to remove something that is still
 * there, because that is the case the caller has to hear about.
 */
static gboolean
vm_teardown(ClawtComputer *computer, GError **error)
{
    ClawtVmComputer *self = CLAWT_VM_COMPUTER(computer);
    g_autofree gchar *state_dir = NULL;
    g_autoptr(GError) local = NULL;
    static const gchar *const leftovers[] = {
        "overlay.qcow2", "overlay-superseded.qcow2", "seed.iso",
        "seed.iso.built", "seed.iso.part", "known_hosts", "ssh-port",
        "id_ed25519", "id_ed25519.pub", "vnc-password", "vnc-password.new",
        NULL
    };
    gsize i;

    /*
     * Stopped first, and by whichever route each backend has.  libvirt
     * refuses to undefine a running domain -- podomation's undefine
     * refuses it too rather than leaving a transient domain behind -- and
     * qemu has to be told to go before its files can be removed.
     */
    if (!clawt_computer_stop(computer, &local))
        g_message("vm %s: could not be stopped cleanly before removal (%s); "
                  "carrying on", self->domain, local->message);

    g_clear_error(&local);

    if (self->backend == CLAWT_VM_BACKEND_LIBVIRT) {
        gboolean known = FALSE;
        gboolean present;

        /*
         * Asked only when there is something to ask about. libvirt logs
         * two alarming lines for a domain that is not there -- it tries
         * the name, then the same string as a UUID -- and this is the
         * ordinary path for an agent that was never started.
         */
        present = libvirt_has_domain(self, &known);

        /*
         * And a question that could not be put is not an answer of no.
         * Below this point the overlay is unlinked, so believing an
         * unreachable libvirt would delete the disk of a guest nobody
         * checked was stopped -- the same reading of unknown as
         * different that cost a running VM its disk once already.
         */
        if (!known) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION,
                        "libvirt could not be asked whether the domain %s "
                        "is still defined, and its disk is not removed on "
                        "a guess. Check that libvirtd is running and that "
                        "%s is reachable, then try again.",
                        self->domain,
                        (self->uri != NULL) ? self->uri : "the session URI");
            return FALSE;
        }

        if (present) {
            if (!libvirt_call(self, "undefine", NULL, error)) {
                g_prefix_error(error, "the libvirt domain %s could not be "
                                      "removed: ", self->domain);
                return FALSE;
            }
        }
    } else {
        g_autoptr(GSubprocess) qemu = qemu_find(self);
        g_autofree gchar *socket_path = qemu_socket_path(self);

        /* It outlasted the stop above, kill and all: its disk is in use. */
        if (qemu != NULL) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION,
                        "qemu for %s is still running, so its disk is not "
                        "removed", self->domain);
            return FALSE;
        }
        if (!qemu_check_no_stray(self, error))
            return FALSE;

        g_unlink(socket_path);
    }

    /*
     * The disk goes with the domain.  It is the guest: keeping it would
     * leave an agent's whole machine behind under a name nothing refers
     * to any more, and a later agent with the same id would silently
     * adopt it instead of starting clean -- which is exactly the
     * confusion this is being called to end.
     *
     * The agent's own *work* is in its workspace on the host, which this
     * never touches.
     */
    state_dir = vm_state_dir(self);

    for (i = 0; leftovers[i] != NULL; i++) {
        g_autofree gchar *path = g_build_filename(state_dir, leftovers[i],
                                                  NULL);

        if (g_unlink(path) != 0 && errno != ENOENT) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION,
                        "the VM is gone but %s could not be removed: %s",
                        path, g_strerror(errno));
            return FALSE;
        }
    }

    {
        g_autofree gchar *seed_dir = g_build_filename(state_dir,
                                                      "cloud-init", NULL);
        g_autofree gchar *user_data = g_build_filename(seed_dir, "user-data",
                                                       NULL);
        g_autofree gchar *meta_data = g_build_filename(seed_dir, "meta-data",
                                                       NULL);

        g_unlink(user_data);
        g_unlink(meta_data);
        g_rmdir(seed_dir);
    }

    /*
     * Left if anything else is in it.  g_rmdir only removes an empty
     * directory, so something put there by hand survives rather than
     * being swept up with the rest.
     */
    g_rmdir(state_dir);

    g_clear_pointer(&self->overlay, g_free);
    g_clear_pointer(&self->seed_iso, g_free);

    clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_ABSENT, NULL);

    return TRUE;
}

/*
 * There is no `podman exec` for a VM, so commands go over SSH.  A guest
 * agent would be an extra thing to install inside every image, and SSH is
 * already there in anything that boots.
 */
static ClawtExecResult *
vm_exec_full(ClawtComputer        *computer,
             const gchar * const  *argv,
             const gchar          *working_dir,
             const gchar          *input,
             guint                 timeout_seconds,
             GCancellable         *cancellable,
             GError              **error)
{
    ClawtVmComputer *self = CLAWT_VM_COMPUTER(computer);
    g_autofree gchar *stdout_text = NULL;
    g_autofree gchar *stderr_text = NULL;
    g_auto(GStrv) ssh_argv = NULL;
    ClawtExecResult *result;
    gboolean truncated = FALSE;
    gint exit_status = 0;

    /*
     * Here as well as on the observe path, because an agent that only
     * ever runs commands in its guest -- never watching the screen from
     * a client -- still deserves a desktop that stays current.  The
     * guard inside makes the second site free.
     */
    vm_maintain_desktop(self);

    ssh_argv = clawt_vm_computer_build_ssh_argv(self, argv, working_dir,
                                                timeout_seconds);

    if (ssh_argv == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_EXEC,
                            "nothing forwards a port to this VM's SSH, so "
                            "commands cannot be run in it. Install passt "
                            "(Fedora: passt) and provision it again, or set "
                            "computer.vm.ssh_host to an address that "
                            "already reaches the guest.");
        return NULL;
    }

    /*
     * ssh runs with -T, so input crosses on its stdin as plain bytes.
     *
     * Through clawt_exec_run(), the ssh backend's own wait, for two
     * reasons.  The deadline: timeout_seconds used to reach ssh only as
     * ConnectTimeout, and g_subprocess_communicate_utf8() waited with no
     * deadline at all -- so `sleep infinity` in a guest held the turn for
     * ever (VENTURE #752).  It is enforced here now, SIGTERM and then
     * SIGKILL, as the ssh backend does.  And the output: it was read
     * whole and cut afterwards, so a guest command printing without end
     * grew the daemon until it ran out of memory (VENTURE #786).  Both
     * streams are bounded as they arrive.
     */
    if (!clawt_exec_run((const gchar * const *)ssh_argv, NULL, input,
                        timeout_seconds, VM_EXEC_TERM_GRACE_SECONDS,
                        cancellable, &exit_status, &stdout_text,
                        &stderr_text, &truncated, error))
        return NULL;

    result = clawt_exec_result_new(exit_status, stdout_text, stderr_text);
    clawt_exec_result_set_truncated(result, truncated);

    return result;
}

static ClawtExecResult *
vm_exec(ClawtComputer        *computer,
        const gchar * const  *argv,
        const gchar          *working_dir,
        guint                 timeout_seconds,
        GCancellable         *cancellable,
        GError              **error)
{
    return vm_exec_full(computer, argv, working_dir, NULL, timeout_seconds,
                        cancellable, error);
}

static ClawtExecResult *
vm_exec_input(ClawtComputer        *computer,
              const gchar * const  *argv,
              const gchar          *working_dir,
              const gchar          *input,
              guint                 timeout_seconds,
              GCancellable         *cancellable,
              GError              **error)
{
    return vm_exec_full(computer, argv, working_dir,
                        input != NULL ? input : "", timeout_seconds,
                        cancellable, error);
}

static gchar *
vm_describe(ClawtComputer *computer)
{
    ClawtVmComputer *self = CLAWT_VM_COMPUTER(computer);
    g_autoptr(GString) out = g_string_new(NULL);

    g_string_append_printf(out,
        "You have %s (%s, %u CPU%s, %u MB RAM, "
        "%u GB disk). It is fully isolated from the host.",
        clawt_computer_is_shared(computer) ? "a virtual machine" : "a virtual machine of your own",
        self->backend == CLAWT_VM_BACKEND_LIBVIRT ? "libvirt" : "QEMU",
        self->cpus, self->cpus == 1 ? "" : "s", self->memory_mb,
        self->disk_gb);

    /*
     * Saying which login the commands arrive as saves the agent guessing
     * at sudo, and saying when there is no route at all saves it a turn
     * spent probing a computer it cannot reach.
     */
    if (self->ssh_host != NULL)
        g_string_append_printf(out, " Commands you run there arrive over "
                                    "SSH as %s.",
                               self->ssh_user != NULL ? self->ssh_user
                                                      : "root");
    else
        g_string_append(out, " Nothing currently forwards a port to it, so "
                             "commands cannot be run in it -- say so rather "
                             "than retrying.");

    clawt_computer_describe_mounts(computer, out);

    return g_string_free(g_steal_pointer(&out), FALSE);
}

static ClawtComputerType
vm_get_computer_type(ClawtComputer *computer)
{
    (void)computer;
    return CLAWT_COMPUTER_VM;
}

static void
clawt_vm_computer_dispose(GObject *object)
{
    ClawtVmComputer *self = CLAWT_VM_COMPUTER(object);

    g_clear_object(&self->bridge);

    G_OBJECT_CLASS(clawt_vm_computer_parent_class)->dispose(object);
}

static void
clawt_vm_computer_finalize(GObject *object)
{
    ClawtVmComputer *self = CLAWT_VM_COMPUTER(object);

    g_clear_pointer(&self->desktop, clawt_guest_desktop_unref);
    g_clear_pointer(&self->domain, g_free);
    g_clear_pointer(&self->uri, g_free);
    g_clear_pointer(&self->image, g_free);
    g_clear_pointer(&self->overlay, g_free);
    g_clear_pointer(&self->ssh_user, g_free);
    g_clear_pointer(&self->ssh_key, g_free);
    g_clear_pointer(&self->ssh_pubkey, g_free);
    g_clear_pointer(&self->ssh_host, g_free);
    g_clear_pointer(&self->seed_iso, g_free);
    g_clear_pointer(&self->uuid, g_free);
    g_clear_pointer(&self->emulator, g_free);
    g_clear_pointer(&self->packages, g_strfreev);
    g_clear_pointer(&self->qmp_socket, g_free);
    wipe_secret(&self->vnc_password);
    g_clear_pointer(&self->vnc_uri, g_free);
    g_mutex_clear(&self->vnc_lock);

    G_OBJECT_CLASS(clawt_vm_computer_parent_class)->finalize(object);
}

static void
clawt_vm_computer_class_init(ClawtVmComputerClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    ClawtComputerClass *computer_class = CLAWT_COMPUTER_CLASS(klass);

    object_class->dispose = clawt_vm_computer_dispose;
    object_class->finalize = clawt_vm_computer_finalize;

    computer_class->provision = vm_provision;
    computer_class->start = vm_start;
    computer_class->stop = vm_stop;
    computer_class->teardown = vm_teardown;
    computer_class->exec = vm_exec;
    computer_class->exec_input = vm_exec_input;
    computer_class->describe = vm_describe;
    computer_class->get_computer_type = vm_get_computer_type;
}

static void
clawt_vm_computer_init(ClawtVmComputer *self)
{
    self->backend = CLAWT_VM_BACKEND_LIBVIRT;
    self->cpus = 2;
    self->memory_mb = 8192;
    self->disk_gb = 128;
    self->ssh_user = g_strdup("root");
    self->ssh_port = 22;
    self->cloud_init = TRUE;
    self->uri = g_strdup("qemu:///session");
    self->session_timeout = VM_SESSION_TIMEOUT_SECONDS;
    g_mutex_init(&self->vnc_lock);
}
