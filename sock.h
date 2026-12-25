#pragma once

#include <stdbool.h>
#include <stddef.h>

/* Maximum number of simultaneous listener clients */
#define SOCK_MAX_CLIENTS 16

/* Longest line a listener will print */
#define SOCK_LINE_MAX 8192

/* Bytes buffered per client; a client further behind than this is dropped */
#define SOCK_CLIENT_BUF 8192

/* ------------------------------------------------------------------ */
/* Server side (used by daemon)                                         */
/* ------------------------------------------------------------------ */

/* A connected listener with its pending output. */
typedef struct {
    int fd;
    size_t len;
    char buf[SOCK_CLIENT_BUF];
    bool snapshot;
} SockClient;

/* Create and bind the Unix socket. Returns fd on success, -1 on error.
 * Removes any stale socket file first. */
int sock_server_init(void);

/* Accept a pending connection. Returns a non-blocking client fd or -1 if
 * none ready. Call only when poll/epoll says the server fd is readable. */
int sock_server_accept(int server_fd);

void sock_client_init(SockClient *client, int fd);

/* Queue a newline-terminated JSON string and write as much as possible.
 * Returns 0 on success (data may still be pending), -1 if the client is
 * dead or too far behind and should be dropped. */
int sock_client_queue(SockClient *client, const char *json);

/* Write pending data. Returns 0 on success (maybe still pending), -1 if
 * the connection is dead. */
int sock_client_flush(SockClient *client);

bool sock_client_has_pending(const SockClient *client);

void sock_client_close(SockClient *client);

/* Queue json to every delta client, dropping any whose connection fails
 * or whose buffer overflows. */
void sock_broadcast_delta(SockClient *clients, int *n_clients, const char *json);

/* Queue json to every snapshot client, same dropping rules. */
void sock_broadcast_snapshot(SockClient *clients, int *n_clients, const char *json);

/* ------------------------------------------------------------------ */
/* Client side (used by nyq listen)                                     */
/* ------------------------------------------------------------------ */

/* Connect to the daemon socket. Returns fd on success or -errno. */
int sock_client_connect(void);

/* Read and print lines from the socket, filtering by type if non-NULL.
 * With snapshot set, the daemon's full-state snapshots are requested and
 * only those are printed. Blocks until the connection closes. */
void sock_client_listen(int fd, const char *type_filter, const char *player_filter,
                        const char *event_filter, bool snapshot);

/* Ask the daemon for the focused app name (focused stream, else focused
 * player) from one snapshot. Returns 0 on success, -1 if unavailable. */
int sock_query_focused_app(char *buf, size_t len);

/* Send one request line to the daemon and read one reply line.
 * Returns 0 on success, -1 if the daemon is unreachable (connect
 * failed), -2 if the request itself failed (no reply). */
int sock_daemon_request(const char *request, char *reply, size_t len);

/* Clean up lock file (called on daemon exit) */
void sock_cleanup(void);
