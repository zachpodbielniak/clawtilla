/*
 * clawtilla-reader.c - The `clawtilla` a container is given
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * An agent with `computer.agent_socket: read` has a read-only socket of its
 * own in its container, and this is the program there that asks it: a git
 * hook runs `clawtilla task show ID --json` and gets the record it would get
 * on the host (VENTURE #1042).
 *
 * libc and nothing else.  It runs in whatever image the agent has, where
 * neither GLib nor clawtilla is installed, so there is no JSON library: a
 * request is written by hand and the one line that answers it is only ever
 * walked, never built into anything.  It decides nothing either.  What may
 * be asked is the daemon's to say, by the socket this arrives on.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#define DEFAULT_SOCKET "/run/clawtilla/daemon.sock"

/* The daemon's own bound on a frame, and a little for the envelope. */
#define MAX_REPLY      (9u * 1024u * 1024u)

/* How long the daemon may take; a hook must not hang on one that does not. */
#define WAIT_SECONDS   (30)

static const char usage[] =
"Usage: clawtilla [--socket PATH] COMMAND\n"
"\n"
"What this container may ask the clawtilla daemon. It reads and changes\n"
"nothing. Every answer is JSON, the same as the host's --json.\n"
"\n"
"  task show ID [--journal] [--json]\n"
"  task list [--history] [--agent ID] [--state STATE] [--origin WHO]\n"
"            [--limit N] [--before CURSOR] [--json]\n"
"  request KIND [PAYLOAD]    any other read verb, with a JSON object\n"
"\n"
"Options:\n"
"  --socket PATH    the socket (default " DEFAULT_SOCKET ")\n"
"  -h, --help       this text\n"
"  --license        the licence\n"
"\n"
"Exit status: 0 answered, 1 refused or not reached, 2 a mistake in the\n"
"command.\n"
"\n"
"Examples:\n"
"  clawtilla task show task-1a2b3c4d --json\n"
"  clawtilla task list --history --agent builder --json\n"
"  clawtilla request decision.list\n"
"  clawtilla request wait.list '{\"agent\":\"builder\"}'\n";

/* A string that grows; the program ends when memory does. */
typedef struct {
    char   *text;
    size_t  length;
    size_t  room;
} Text;

static void
text_add_n(Text *self, const char *bytes, size_t length)
{
    if (self->length + length + 1 > self->room) {
        size_t room = (self->room > 0) ? self->room : 256;
        char *grown;

        while (room < self->length + length + 1)
            room *= 2;

        grown = realloc(self->text, room);
        if (grown == NULL) {
            fputs("clawtilla: out of memory\n", stderr);
            exit(1);
        }

        self->text = grown;
        self->room = room;
    }

    memcpy(self->text + self->length, bytes, length);
    self->length += length;
    self->text[self->length] = '\0';
}

static void
text_add(Text *self, const char *string)
{
    text_add_n(self, string, strlen(string));
}

/* @string as a JSON string, quotes and all. */
static void
text_add_quoted(Text *self, const char *string)
{
    const unsigned char *p;

    text_add_n(self, "\"", 1);

    for (p = (const unsigned char *)string; *p != '\0'; p++) {
        char escaped[8];

        if (*p == '"' || *p == '\\') {
            escaped[0] = '\\';
            escaped[1] = (char)*p;
            text_add_n(self, escaped, 2);
        } else if (*p < 0x20) {
            snprintf(escaped, sizeof escaped, "\\u%04x", *p);
            text_add(self, escaped);
        } else {
            text_add_n(self, (const char *)p, 1);
        }
    }

    text_add_n(self, "\"", 1);
}

/* `"name":` in an object that already has @self->length > 1 of members. */
static void
text_add_member(Text *self, const char *name)
{
    if (self->length > 1)
        text_add_n(self, ",", 1);

    text_add_quoted(self, name);
    text_add_n(self, ":", 1);
}

/* ── Walking the answer ──────────────────────────────────────────── */

static const char *
skip_space(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        p++;

    return p;
}

/* Past the string that starts at @p, or NULL when it does not end. */
static const char *
skip_string(const char *p)
{
    if (*p != '"')
        return NULL;

    for (p++; *p != '\0'; p++) {
        if (*p == '\\' && p[1] != '\0')
            p++;
        else if (*p == '"')
            return p + 1;
    }

    return NULL;
}

/* Past the value that starts at @p, whatever it is, or NULL. */
static const char *
skip_value(const char *p)
{
    size_t depth = 0;

    do {
        p = skip_space(p);

        if (*p == '"') {
            p = skip_string(p);
            if (p == NULL)
                return NULL;
        } else if (*p == '{' || *p == '[') {
            depth++;
            p++;
        } else if (*p == '}' || *p == ']') {
            if (depth == 0)
                return NULL;
            depth--;
            p++;
        } else if (depth > 0 && (*p == ',' || *p == ':')) {
            p++;
        } else {
            size_t length = strcspn(p, ",:{}[]\" \t\r\n");

            if (length == 0)
                return NULL;
            p += length;
        }
    } while (depth > 0);

    return p;
}

/*
 * The value of @name in the object at @json, its end in @end.  The
 * object's own members only: a "payload" inside a result is not one.
 */
static const char *
find_member(const char *json, const char *name, const char **end)
{
    size_t length = strlen(name);
    const char *p = skip_space(json);

    if (*p != '{')
        return NULL;

    p = skip_space(p + 1);

    while (*p == '"') {
        const char *key = p + 1;
        const char *after = skip_string(p);
        const char *value;

        if (after == NULL)
            return NULL;

        p = skip_space(after);
        if (*p != ':')
            return NULL;

        value = skip_space(p + 1);
        p = skip_value(value);
        if (p == NULL)
            return NULL;

        if ((size_t)(after - 1 - key) == length &&
            memcmp(key, name, length) == 0) {
            *end = p;
            return value;
        }

        p = skip_space(p);
        if (*p == ',')
            p = skip_space(p + 1);
    }

    return NULL;
}

/* The string at @p as text: an error message, for a person to read. */
static void
print_string(FILE *out, const char *p, const char *end)
{
    for (p++; p < end - 1; p++) {
        unsigned int code;

        if (*p != '\\') {
            putc(*p, out);
            continue;
        }

        p++;
        if (*p == 'n' || *p == 't' || *p == 'r')
            putc(*p == 'n' ? '\n' : ' ', out);
        else if (*p == 'u' && sscanf(p + 1, "%4x", &code) == 1) {
            putc(code >= 0x20 && code < 0x7f ? (int)code : '?', out);
            p += 4;
        } else
            putc(*p, out);
    }
}

static void
newline(FILE *out, size_t depth)
{
    putc('\n', out);
    while (depth-- > 0)
        fputs("  ", out);
}

/*
 * The value from @p to @end, laid out as the host's `clawtilla --json`
 * lays it out, so a script that reads one reads the other.  Strings and
 * numbers are copied as they stand.
 */
static void
print_pretty(FILE *out, const char *p, const char *end)
{
    size_t depth = 0;

    for (p = skip_space(p); p < end; p = skip_space(p)) {
        const char *next = NULL;

        if (*p == '{' || *p == '[') {
            putc(*p, out);
            p = skip_space(p + 1);
            if (*p == '}' || *p == ']') {
                putc(*p, out);
                p++;
            } else {
                newline(out, ++depth);
            }
        } else if (*p == '}' || *p == ']') {
            newline(out, --depth);
            putc(*p, out);
            p++;
        } else if (*p == ',') {
            putc(',', out);
            newline(out, depth);
            p++;
        } else if (*p == ':') {
            fputs(" : ", out);
            p++;
        } else {
            next = (*p == '"') ? skip_string(p) : skip_value(p);
            if (next == NULL)
                break;
            fwrite(p, 1, (size_t)(next - p), out);
            p = next;
        }
    }

    putc('\n', out);
}

/* ── Asking ──────────────────────────────────────────────────────── */

static int
dial(const char *path)
{
    struct sockaddr_un address;
    struct timeval wait;
    int fd;

    memset(&address, 0, sizeof address);
    address.sun_family = AF_UNIX;

    if (strlen(path) >= sizeof address.sun_path) {
        fprintf(stderr, "clawtilla: %s is too long for a socket path\n", path);
        return -1;
    }
    strcpy(address.sun_path, path);

    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 ||
        connect(fd, (struct sockaddr *)&address, sizeof address) != 0) {
        fprintf(stderr, "clawtilla: the daemon cannot be reached at %s: %s\n",
                path, strerror(errno));
        if (errno == EACCES || errno == EPERM)
            fputs("clawtilla: only the container's root may use it\n",
                  stderr);
        if (fd >= 0)
            close(fd);
        return -1;
    }

    memset(&wait, 0, sizeof wait);
    wait.tv_sec = WAIT_SECONDS;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof wait);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &wait, sizeof wait);

    return fd;
}

/*
 * The answer to task.list, as the host's `task list --json` prints it: the
 * tasks and nothing else on stdout, and on stderr, on one line, where the
 * next page starts and what could not be read.
 */
static void
print_task_page(const char *answer)
{
    static const struct {
        const char *name;
        const char *missing;
    } page[] = {
        { "next", "null" }, { "skipped", "0" }, { "omitted", "0" },
        { "skipped_tasks", "[]" }
    };
    const char *end;
    const char *value = find_member(answer, "tasks", &end);
    size_t i;

    if (value != NULL)
        print_pretty(stdout, value, end);
    else
        fputs("[]\n", stdout);

    for (i = 0; i < sizeof page / sizeof page[0]; i++) {
        fprintf(stderr, "%s\"%s\":", i == 0 ? "{" : ",", page[i].name);
        value = find_member(answer, page[i].name, &end);
        if (value != NULL)
            fwrite(value, 1, (size_t)(end - value), stderr);
        else
            fputs(page[i].missing, stderr);
    }
    fputs("}\n", stderr);
}

/* Sends one request and prints what came back.  The exit status. */
static int
ask(const char *path, const char *kind, const char *payload)
{
    Text request = { NULL, 0, 0 };
    Text reply = { NULL, 0, 0 };
    const char *value;
    const char *end;
    size_t sent = 0;
    int status = 1;
    int fd = dial(path);

    if (fd < 0)
        return 1;

    text_add(&request, "{\"v\":1,\"id\":\"1\",\"kind\":");
    text_add_quoted(&request, kind);
    text_add(&request, ",\"payload\":");
    text_add(&request, payload);
    text_add(&request, "}\n");

    while (sent < request.length) {
        ssize_t n = send(fd, request.text + sent, request.length - sent,
                         MSG_NOSIGNAL);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            fprintf(stderr, "clawtilla: the request could not be sent: %s\n",
                    strerror(errno));
            goto out;
        }
        sent += (size_t)n;
    }

    /* One line.  Bounded, though the other end is the daemon. */
    while (reply.length == 0 || reply.text[reply.length - 1] != '\n') {
        char chunk[65536];
        ssize_t n = read(fd, chunk, sizeof chunk);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            fprintf(stderr, "clawtilla: the daemon did not answer: %s\n",
                    n == 0 ? "it closed the connection"
                    : (errno == EAGAIN || errno == EWOULDBLOCK)
                        ? "it took too long" : strerror(errno));
            goto out;
        }
        if (reply.length + (size_t)n > MAX_REPLY) {
            fputs("clawtilla: the answer is too large\n", stderr);
            goto out;
        }
        text_add_n(&reply, chunk, (size_t)n);
    }

    value = find_member(reply.text, "ok", &end);

    if (value != NULL && strncmp(value, "true", 4) == 0) {
        value = find_member(reply.text, "payload", &end);
        if (value == NULL)
            fputs("{}\n", stdout);
        else if (strcmp(kind, "task.list") == 0)
            print_task_page(value);
        else
            print_pretty(stdout, value, end);

        /* A full disk or a closed pipe is not an answer. */
        if (fflush(stdout) != 0) {
            fprintf(stderr, "clawtilla: %s\n", strerror(errno));
            goto out;
        }
        status = 0;
        goto out;
    }

    value = find_member(reply.text, "error", &end);
    fputs("clawtilla: ", stderr);
    if (value != NULL && *value == '"')
        print_string(stderr, value, end);
    else
        fputs("the daemon's answer could not be read", stderr);
    putc('\n', stderr);

out:
    free(request.text);
    free(reply.text);
    close(fd);

    return status;
}

/* ── The commands ────────────────────────────────────────────────── */

static int
mistake(const char *what, const char *which)
{
    fprintf(stderr, "clawtilla: %s%s%s\n\n%s", what,
            which != NULL ? " " : "", which != NULL ? which : "", usage);

    return 2;
}

static int
task_show(const char *path, int argc, char **argv)
{
    Text payload = { NULL, 0, 0 };
    const char *id = NULL;
    const char *journal = "false";
    int status;
    int i;

    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--journal") == 0)
            journal = "true";
        else if (strcmp(argv[i], "--json") == 0)
            continue;
        else if (argv[i][0] == '-' || id != NULL)
            return mistake("task show does not take", argv[i]);
        else
            id = argv[i];
    }

    if (id == NULL)
        return mistake("task show needs a task's id", NULL);

    text_add(&payload, "{");
    text_add_member(&payload, "task");
    text_add_quoted(&payload, id);
    text_add_member(&payload, "journal");
    text_add(&payload, journal);
    text_add(&payload, "}");

    status = ask(path, "task.show", payload.text);
    free(payload.text);

    return status;
}

static int
task_list(const char *path, int argc, char **argv)
{
    static const char *const words[] = {
        "--state", "--agent", "--origin", "--before", "--limit", NULL
    };
    Text payload = { NULL, 0, 0 };
    int status;
    int i;

    text_add(&payload, "{");

    for (i = 0; i < argc; i++) {
        const char *option = argv[i];
        const char *value = (i + 1 < argc) ? argv[i + 1] : NULL;
        int w;

        if (strcmp(option, "--json") == 0)
            continue;

        if (strcmp(option, "--history") == 0) {
            text_add_member(&payload, "history");
            text_add(&payload, "true");
            continue;
        }

        for (w = 0; words[w] != NULL && strcmp(words[w], option) != 0; w++)
            ;

        if (words[w] == NULL || value == NULL) {
            free(payload.text);
            return mistake(words[w] == NULL ? "task list does not take"
                                            : "a value is missing after",
                           option);
        }

        text_add_member(&payload, option + 2);

        /*
         * A count goes as a number, and so does a bare time: the daemon
         * reads --before as either, by its type.
         */
        if (value[0] != '\0' && strlen(value) < 19 &&
            strspn(value, "0123456789") == strlen(value) &&
            (value[0] != '0' || value[1] == '\0') &&
            (strcmp(option, "--limit") == 0 ||
             strcmp(option, "--before") == 0)) {
            text_add(&payload, value);
        } else if (strcmp(option, "--limit") == 0) {
            free(payload.text);
            return mistake("--limit needs a number, not", value);
        } else {
            text_add_quoted(&payload, value);
        }
        i++;
    }

    text_add(&payload, "}");

    status = ask(path, "task.list", payload.text);
    free(payload.text);

    return status;
}

static int
request(const char *path, int argc, char **argv)
{
    const char *payload = (argc > 1) ? argv[1] : "{}";
    const char *end;
    const char *p;

    if (argc < 1 || argc > 2)
        return mistake("request takes a kind and one JSON object", NULL);

    /* One object on one line, or the frame around it is not one. */
    payload = skip_space(payload);
    end = (*payload == '{') ? skip_value(payload) : NULL;

    if (end == NULL || *skip_space(end) != '\0')
        return mistake("not a JSON object:", payload);

    for (p = payload; *p != '\0'; p++) {
        if (*p == '\n' || *p == '\r')
            return mistake("the JSON object must be on one line", NULL);
    }

    return ask(path, argv[0], payload);
}

int
main(int argc, char **argv)
{
    const char *path = DEFAULT_SOCKET;
    int i = 1;

    while (i < argc && argv[i][0] == '-') {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            fputs(usage, stdout);
            return 0;
        }

        if (strcmp(argv[i], "--license") == 0) {
            puts("clawtilla-reader is free software under the GNU Affero "
                 "General Public\nLicense, version 3 or any later version "
                 "(AGPL-3.0-or-later).");
            return 0;
        }

        if (strcmp(argv[i], "--socket") != 0 || i + 1 >= argc)
            return mistake("unknown option", argv[i]);

        path = argv[i + 1];
        i += 2;
    }

    if (i >= argc)
        return mistake("a command is missing", NULL);

    if (strcmp(argv[i], "request") == 0)
        return request(path, argc - i - 1, argv + i + 1);

    if (strcmp(argv[i], "task") == 0 && i + 1 < argc) {
        if (strcmp(argv[i + 1], "show") == 0)
            return task_show(path, argc - i - 2, argv + i + 2);
        if (strcmp(argv[i + 1], "list") == 0)
            return task_list(path, argc - i - 2, argv + i + 2);
    }

    return mistake("this container cannot ask for", argv[i]);
}
