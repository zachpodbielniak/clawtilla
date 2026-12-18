/*
 * clawt-test-stall.h - An HTTP server that sends a large body and then stalls
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A body cap that is checked after the body has been read is not a cap:
 * the memory is already spent, and a server that never finishes the body
 * holds the request open until the session timeout.  This server answers
 * one path with ClawtTestStall.sent bytes -- under a Content-Length far
 * larger than that, or as chunks -- and then holds the connection open
 * without finishing.  A client with a real cap refuses at once; a client
 * that reads the whole body first waits for the rest, and a test with a
 * short watchdog sees it hang.  Every other path is a 404.
 *
 * Plain sockets on a thread of its own, so it answers while the test's
 * context is busy in the code under test.
 */

#ifndef CLAWT_TEST_STALL_H
#define CLAWT_TEST_STALL_H

#include <glib.h>

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CLAWT_TEST_STALL_MAX_HELD (8)

typedef struct {
	gchar    *path;      /* the one path that stalls */
	gboolean  chunked;   /* chunks instead of an oversized Content-Length */
	gsize     sent;      /* body bytes written before the stall */
	guint16   port;
	gint      listen_fd;
	gint      held[CLAWT_TEST_STALL_MAX_HELD];
	guint     n_held;
	gint      stop;
	gint      stalled;   /* how many requests reached the stall */
	GThread  *thread;
} ClawtTestStall;

/* send() until done or the peer is gone. MSG_NOSIGNAL: a closed peer is EPIPE, not a signal. */
static inline gboolean
clawt_test_stall_send(gint fd, const gchar *data, gsize length)
{
	gsize done = 0;
	gssize n;

	while (done < length) {
		n = send(fd, data + done, length - done, MSG_NOSIGNAL);

		if (n < 0 && errno == EINTR)
			continue;

		if (n <= 0)
			return FALSE;

		done += (gsize)n;
	}

	return TRUE;
}

/* The request head, up to the blank line. NULL when the peer went away. */
static inline gchar *
clawt_test_stall_read_head(gint fd)
{
	GString *head = g_string_new(NULL);
	gchar buf[1024];
	gssize n;

	while (strstr(head->str, "\r\n\r\n") == NULL && head->len < 16384) {
		n = recv(fd, buf, sizeof(buf), 0);

		if (n < 0 && errno == EINTR)
			continue;

		if (n <= 0) {
			g_string_free(head, TRUE);
			return NULL;
		}

		g_string_append_len(head, buf, n);
	}

	return g_string_free(head, FALSE);
}

static inline void
clawt_test_stall_serve(ClawtTestStall *stall, gint fd)
{
	g_autofree gchar *head = NULL;
	g_auto(GStrv) parts = NULL;
	g_autofree gchar *target = NULL;
	gchar *query;
	gchar chunk[16384];
	gsize written = 0;
	struct timeval tv;

	/* The client that stops reading must not stall this thread too. */
	tv.tv_sec = 2;
	tv.tv_usec = 0;
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	head = clawt_test_stall_read_head(fd);

	if (head == NULL) {
		close(fd);
		return;
	}

	parts = g_strsplit(head, " ", 3);
	target = g_strdup(parts[0] != NULL && parts[1] != NULL ? parts[1] : "");
	query = strchr(target, '?');

	if (query != NULL)
		*query = '\0';

	if (g_strcmp0(target, stall->path) != 0) {
		static const gchar not_found[] =
			"HTTP/1.1 404 Not Found\r\nContent-Type: application/json\r\n"
			"Content-Length: 2\r\nConnection: close\r\n\r\n{}";

		clawt_test_stall_send(fd, not_found, sizeof(not_found) - 1);
		close(fd);
		return;
	}

	g_atomic_int_inc(&stall->stalled);

	if (stall->chunked) {
		static const gchar headers[] =
			"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
			"Transfer-Encoding: chunked\r\n\r\n";
		g_autofree gchar *size_line = g_strdup_printf("%zx\r\n",
		                                              sizeof(chunk));

		clawt_test_stall_send(fd, headers, sizeof(headers) - 1);
		memset(chunk, ' ', sizeof(chunk));

		while (written < stall->sent) {
			if (!clawt_test_stall_send(fd, size_line, strlen(size_line)) ||
			    !clawt_test_stall_send(fd, chunk, sizeof(chunk)) ||
			    !clawt_test_stall_send(fd, "\r\n", 2))
				break;

			written += sizeof(chunk);
		}
	} else {
		static const gchar headers[] =
			"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
			"Content-Length: 1073741824\r\n\r\n";

		clawt_test_stall_send(fd, headers, sizeof(headers) - 1);
		memset(chunk, ' ', sizeof(chunk));

		while (written < stall->sent) {
			if (!clawt_test_stall_send(fd, chunk, sizeof(chunk)))
				break;

			written += sizeof(chunk);
		}
	}

	/* Held open, unfinished, until the test stops the server. */
	if (stall->n_held < CLAWT_TEST_STALL_MAX_HELD)
		stall->held[stall->n_held++] = fd;
	else
		close(fd);
}

static inline gpointer
clawt_test_stall_thread(gpointer data)
{
	ClawtTestStall *stall = data;
	struct pollfd pfd;
	gint fd;

	while (!g_atomic_int_get(&stall->stop)) {
		pfd.fd = stall->listen_fd;
		pfd.events = POLLIN;
		pfd.revents = 0;

		if (poll(&pfd, 1, 50) <= 0)
			continue;

		fd = accept(stall->listen_fd, NULL, NULL);

		if (fd < 0)
			continue;

		clawt_test_stall_serve(stall, fd);
	}

	return NULL;
}

/* Starts on 127.0.0.1 and an ephemeral port. @path is the one that stalls. */
static inline ClawtTestStall *
clawt_test_stall_start(const gchar *path, gboolean chunked, gsize sent)
{
	ClawtTestStall *stall = g_new0(ClawtTestStall, 1);
	struct sockaddr_in addr;
	socklen_t length = sizeof(addr);
	gint one = 1;

	stall->path = g_strdup(path);
	stall->chunked = chunked;
	stall->sent = sent;
	stall->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
	g_assert_cmpint(stall->listen_fd, >=, 0);
	setsockopt(stall->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = 0;
	g_assert_cmpint(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr), ==, 1);
	g_assert_cmpint(bind(stall->listen_fd, (struct sockaddr *)&addr,
	                     sizeof(addr)), ==, 0);
	g_assert_cmpint(listen(stall->listen_fd, 8), ==, 0);
	g_assert_cmpint(getsockname(stall->listen_fd, (struct sockaddr *)&addr,
	                            &length), ==, 0);
	stall->port = ntohs(addr.sin_port);
	stall->thread = g_thread_new("stall-server", clawt_test_stall_thread,
	                             stall);

	return stall;
}

static inline gchar *
clawt_test_stall_base(ClawtTestStall *stall)
{
	return g_strdup_printf("http://127.0.0.1:%u", (guint)stall->port);
}

static inline void
clawt_test_stall_stop(ClawtTestStall *stall)
{
	guint i;

	g_atomic_int_set(&stall->stop, 1);
	g_thread_join(stall->thread);

	for (i = 0; i < stall->n_held; i++)
		close(stall->held[i]);

	close(stall->listen_fd);
	g_free(stall->path);
	g_free(stall);
}

#endif /* CLAWT_TEST_STALL_H */
