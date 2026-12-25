#include "sock.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>

#include <cJSON.h>

/* Held for the daemon's lifetime; the kernel drops the flock on exit. */
static int lock_fd = -1;

/* Socket path */

static const char *runtime_dir(void) {
    static const char *runtime;
    static bool checked;

    if (!checked) {
        checked = true;
        runtime = getenv("XDG_RUNTIME_DIR");
        if (!runtime)
            fprintf(stderr, "nyq: XDG_RUNTIME_DIR not set\n");
    }
    return runtime;
}

static int make_path(char *buf, size_t size, const char *name) {
    const char *runtime = runtime_dir();
    if (!runtime)
        return -1;

    int n = snprintf(buf, size, "%s/%s", runtime, name);
    if (n < 0 || (size_t)n >= size) {
        fprintf(stderr, "nyq: path too long for %s\n", name);
        return -1;
    }
    return 0;
}

static const char *cached_path(char *path, size_t size, int *state, const char *name) {
    if (*state == 0)
        *state = make_path(path, size, name) == 0 ? 1 : -1;
    return *state > 0 ? path : NULL;
}

static const char *sock_path(void) {
    static char path[108];
    static int state; /* 0 = not built, 1 = ok, -1 = failed */
    return cached_path(path, sizeof(path), &state, "nyq.sock");
}

static const char *lock_path(void) {
    static char path[4096];
    static int state;
    return cached_path(path, sizeof(path), &state, "nyq.lock");
}

static void lock_release(void) {
    if (lock_fd >= 0) {
        close(lock_fd);
        lock_fd = -1;
    }
}

void sock_cleanup(void) {
    lock_release();
}

/* Server */

int sock_server_init(void) {
    const char *lockfile = lock_path();
    if (!lockfile)
        return -1;

    lock_fd = open(lockfile, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lock_fd < 0) {
        perror("nyq: lock file");
        return -1;
    }

    if (flock(lock_fd, LOCK_EX | LOCK_NB) < 0) {
        if (errno == EWOULDBLOCK) {
            char buf[32] = {0};
            long pid = pread(lock_fd, buf, sizeof(buf) - 1, 0) > 0 ? strtol(buf, NULL, 10) : 0;
            if (pid > 0)
                fprintf(stderr, "nyq: daemon already running (pid %ld)\n", pid);
            else
                fprintf(stderr, "nyq: daemon already running\n");
        } else {
            perror("nyq: flock");
        }
        lock_release();
        return -1;
    }

    /* pid is informational; the flock is what guards the socket */
    char pidbuf[32];
    int pidlen = snprintf(pidbuf, sizeof(pidbuf), "%d\n", (int)getpid());
    if (ftruncate(lock_fd, 0) == 0 && write(lock_fd, pidbuf, (size_t)pidlen) < 0)
        perror("nyq: lock file write");

    const char *path = sock_path();
    if (!path) {
        lock_release();
        return -1;
    }

    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

    /* Refuse if a daemon still answers on the socket (e.g. one started
     * before the lock was flock-based), then drop a stale socket file. */
    int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (probe >= 0) {
        if (connect(probe, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            close(probe);
            fprintf(stderr, "nyq: daemon already running\n");
            lock_release();
            return -1;
        }
        close(probe);
    }
    unlink(path);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        perror("nyq: socket");
        lock_release();
        return -1;
    }

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("nyq: bind");
        close(fd);
        lock_release();
        return -1;
    }

    if (listen(fd, 64) < 0) {
        perror("nyq: listen");
        close(fd);
        lock_release();
        return -1;
    }

    return fd;
}

int sock_server_accept(int server_fd) {
    int client = accept4(server_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (client < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            perror("nyq: accept");
        return -1;
    }
    return client;
}

void sock_client_init(SockClient *client, int fd) {
    client->fd = fd;
    client->len = 0;
    client->snapshot = false;
}

int sock_client_flush(SockClient *client) {
    size_t off = 0;

    while (off < client->len) {
        ssize_t w = write(client->fd, client->buf + off, client->len - off);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            return -1;
        }
        off += (size_t)w;
    }

    if (off > 0) {
        memmove(client->buf, client->buf + off, client->len - off);
        client->len -= off;
    }
    return 0;
}

int sock_client_queue(SockClient *client, const char *json) {
    size_t n = strlen(json);

    if (client->len + n > sizeof(client->buf))
        return -1;

    memcpy(client->buf + client->len, json, n);
    client->len += n;
    return sock_client_flush(client);
}

bool sock_client_has_pending(const SockClient *client) {
    return client->len > 0;
}

void sock_client_close(SockClient *client) {
    if (client->fd >= 0) {
        close(client->fd);
        client->fd = -1;
    }
    client->len = 0;
}

static void broadcast_to(SockClient *clients, int *n_clients, const char *json, bool snapshot) {
    int i = 0;

    while (i < *n_clients) {
        if (clients[i].snapshot != snapshot) {
            i++;
            continue;
        }
        if (sock_client_queue(&clients[i], json) < 0) {
            sock_client_close(&clients[i]);
            clients[i] = clients[--(*n_clients)];
        } else {
            i++;
        }
    }
}

void sock_broadcast_delta(SockClient *clients, int *n_clients, const char *json) {
    broadcast_to(clients, n_clients, json, false);
}

void sock_broadcast_snapshot(SockClient *clients, int *n_clients, const char *json) {
    broadcast_to(clients, n_clients, json, true);
}

/* Client */

int sock_client_connect(void) {
    const char *path = sock_path();
    if (!path)
        return -EINVAL;

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -errno;

    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        int err = errno;
        close(fd);
        return -err;
    }

    return fd;
}

static bool in_list(const char *list, const char *value) {
    if (!list || !value || !value[0])
        return false;
    if (strcmp(list, "all") == 0)
        return true;

    size_t n = strlen(value);
    const char *p = list;
    while (p && *p) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (len == n && strncmp(p, value, n) == 0)
            return true;
        p = comma ? comma + 1 : NULL;
    }
    return false;
}

void sock_client_listen(int fd, const char *type_filter, const char *player_filter,
                        const char *event_filter, bool snapshot) {
    char buf[2048];
    char line[SOCK_LINE_MAX];
    int line_len = 0;

    if (snapshot) {
        const char request[] = "snapshot\n";
        if (write(fd, request, sizeof(request) - 1) < 0)
            return;
    }

    while (1) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n <= 0)
            break; /* daemon closed or error */

        for (ssize_t i = 0; i < n; i++) {
            char c = buf[i];

            if (c == '\n') {
                line[line_len] = '\0';

                /* apply filters if set */
                int pass = 1;

                if (snapshot) {
                    /* skip the delta initial-state burst */
                    cJSON *root = cJSON_Parse(line);
                    pass = root && cJSON_GetObjectItemCaseSensitive(root, "changed") != NULL;
                    cJSON_Delete(root);
                } else if (type_filter || player_filter) {
                    cJSON *root = cJSON_Parse(line);
                    if (root) {
                        if (type_filter) {
                            cJSON *t = cJSON_GetObjectItemCaseSensitive(root, "type");
                            if (!cJSON_IsString(t) || strcmp(t->valuestring, type_filter) != 0)
                                pass = 0;
                        }
                        if (pass && player_filter) {
                            cJSON *nm = cJSON_GetObjectItemCaseSensitive(root, "name");
                            if (!cJSON_IsString(nm) ||
                                strstr(nm->valuestring, player_filter) == NULL)
                                pass = 0;
                        }
                        if (pass && event_filter) {
                            cJSON *kd = cJSON_GetObjectItemCaseSensitive(root, "kind");
                            if (!cJSON_IsString(kd) || !in_list(event_filter, kd->valuestring))
                                pass = 0;
                        }
                        cJSON_Delete(root);
                    } else {
                        pass = 0;
                    }
                }

                if (pass) {
                    puts(line);
                    fflush(stdout);
                }

                line_len = 0;
            } else {
                if (line_len < (int)sizeof(line) - 1)
                    line[line_len++] = c;
            }
        }
    }
}

static int read_line(int fd, char *buf, size_t cap) {
    size_t n = 0;
    while (n + 1 < cap) {
        char c;
        if (read(fd, &c, 1) <= 0)
            return -1;
        if (c == '\n')
            break;
        buf[n++] = c;
    }
    buf[n] = '\0';
    return (int)n;
}

static int connect_timeout(void) {
    int fd = sock_client_connect();
    if (fd < 0)
        return -1;
    struct timeval tv = {2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

int sock_daemon_request(const char *request, char *reply, size_t len) {
    reply[0] = '\0';
    int fd = connect_timeout();
    if (fd < 0)
        return -1;
    if (write(fd, request, strlen(request)) < 0) {
        close(fd);
        return -2;
    }
    char *line = malloc(8192);
    if (!line) {
        close(fd);
        return -2;
    }
    int rc = -2;
    while (read_line(fd, line, 8192) >= 0) {
        if (strstr(line, "\"reply\":true") || line[0] == '[') {
            snprintf(reply, len, "%s", line);
            rc = 0;
            break;
        }
    }
    free(line);
    close(fd);
    return rc;
}

int sock_query_focused_app(char *buf, size_t len) {
    buf[0] = '\0';
    int fd = connect_timeout();
    if (fd < 0)
        return -1;

    const char request[] = "snapshot\n";
    if (write(fd, request, sizeof(request) - 1) < 0) {
        close(fd);
        return -1;
    }

    char *line = malloc(65536);
    if (!line) {
        close(fd);
        return -1;
    }

    int found = -1;
    while (read_line(fd, line, 65536) >= 0) {
        cJSON *root = cJSON_Parse(line);
        if (!root || !cJSON_GetObjectItemCaseSensitive(root, "changed")) {
            cJSON_Delete(root);
            continue;
        }

        const char *name = NULL;
        cJSON *streams = cJSON_GetObjectItemCaseSensitive(root, "streams");
        if (cJSON_IsArray(streams)) {
            cJSON *it;
            cJSON_ArrayForEach(it, streams) {
                cJSON *f = cJSON_GetObjectItemCaseSensitive(it, "focused");
                cJSON *nm = cJSON_GetObjectItemCaseSensitive(it, "name");
                if (f && cJSON_IsTrue(f) && nm && cJSON_IsString(nm)) {
                    name = nm->valuestring;
                    break;
                }
            }
        }
        if (!name) {
            cJSON *fp = cJSON_GetObjectItemCaseSensitive(root, "focused-player");
            if (fp && cJSON_IsString(fp))
                name = fp->valuestring;
        }
        if (name && name[0]) {
            snprintf(buf, len, "%s", name);
            found = 0;
        }
        cJSON_Delete(root);
        break;
    }

    free(line);
    close(fd);
    return found;
}
