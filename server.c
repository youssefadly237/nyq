#include "daemon.h"
#include "daemon-internal.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <poll.h>
#include <time.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>

#include <systemd/sd-bus.h>

#include <cJSON.h>

ServerState *g_server = NULL;

static const char *const event_kind_names[KIND_MAX] = {
    [KIND_SNAPSHOT] = "snapshot",
    [KIND_LINK] = "link",
    [KIND_SINK] = "sink",
    [KIND_SINK_ADDED] = "sink-added",
    [KIND_SINK_REMOVED] = "sink-removed",
    [KIND_SINK_VOLUME] = "sink-volume",
    [KIND_SINK_MUTE] = "sink-mute",
    [KIND_DEFAULT_SINK] = "default-sink",
    [KIND_STREAM_ADDED] = "stream-added",
    [KIND_STREAM_REMOVED] = "stream-removed",
    [KIND_STREAM_MOVED] = "stream-moved",
    [KIND_STREAM_SWITCH] = "stream-switch",
    [KIND_PLAYER] = "player",
    [KIND_PLAYER_ADDED] = "player-added",
    [KIND_PLAYER_REMOVED] = "player-removed",
    [KIND_PLAYER_SWITCH] = "player-switch",
    [KIND_SONG_CHANGE] = "song-change",
    [KIND_PLAYER_STATUS] = "player-status",
    [KIND_PLAYER_VOLUME] = "player-volume",
    [KIND_PLAYER_MUTE] = "player-mute",
    [KIND_PLAYER_LOOP] = "player-loop",
    [KIND_PLAYER_SHUFFLE] = "player-shuffle",
    [KIND_PLAYER_POSITION] = "player-position",
};

const char *kind_name(enum EventKind kind) {
    const char *name = kind < KIND_MAX ? event_kind_names[kind] : NULL;
    return name ? name : "unknown";
}

/* Broadcast one event line to delta clients, then a fresh snapshot to
 * snapshot clients, in delta-then-snapshot order. Frees line. */
static void emit_line(char *line, const char *kind) {
    if (!g_server) {
        free(line);
        return;
    }
    if (line)
        sock_broadcast_delta(g_server->clients, g_server->n_clients, line);
    if (has_snapshot_client(g_server->clients, *g_server->n_clients)) {
        cJSON *root = build_snapshot(kind);
        char *snap = json_line(root);
        cJSON_Delete(root);
        if (snap) {
            sock_broadcast_snapshot(g_server->clients, g_server->n_clients, snap);
            free(snap);
        }
    }
    free(line);
    clients_epoll_update(g_server->epfd, g_server->clients, *g_server->n_clients);
}

/* Serialize a cJSON object to a newline-terminated string and broadcast
 * it. Frees root. */
void emit_event_json(cJSON *root) {
    cJSON *kind = cJSON_GetObjectItemCaseSensitive(root, "kind");
    if (!cJSON_IsString(kind))
        kind = cJSON_GetObjectItemCaseSensitive(root, "type");
    char kind_str[32] = "";
    if (cJSON_IsString(kind) && kind->valuestring)
        s_copy(kind_str, sizeof(kind_str), kind->valuestring);

    char *line = json_line(root);
    cJSON_Delete(root);
    emit_line(line, kind_str);
}

/* Event that only refreshes snapshot clients (e.g. link changes). */
void emit_internal(enum EventKind kind) {
    emit_line(NULL, kind_name(kind));
}

bool has_snapshot_client(SockClient *clients, int n_clients) {
    for (int i = 0; i < n_clients; i++)
        if (clients[i].snapshot)
            return true;
    return false;
}

/* Recovery for a lost echo: on the tick, send the next step toward
 * desired, or drop the in-flight mark if desired was already sent. */
static void daemon_resend_pending_volumes(void) {
    if (!g_pw)
        return;

    pw_loop_lock(g_pw->loop);
    for (int i = 0; i < g_pw->n_sinks; i++) {
        DaemonSink *sk = &g_pw->sinks[i];
        if (sk->base.id == 0 || !sk->base.has_sent)
            continue;
        if (sk->base.has_desired && fabsf(sk->base.desired_level - sk->base.sent_level) >= 0.01f) {
            daemon_sink_send_volume(sk, daemon_step_toward(sk->base.level, sk->base.desired_level));
        } else {
            sk->base.has_sent = false;
        }
    }
    pw_loop_unlock(g_pw->loop);
}

/* Push a fresh Position for the focused player once a second so consumers
 * can draw a progress bar without polling. */
static void refresh_position(SockClient *clients, int n_clients) {
    daemon_resend_pending_volumes();

    char busname[128] = {0};
    char status[32] = {0};
    sd_bus *bus = NULL;

    if (!has_snapshot_client(clients, n_clients))
        return;

    if (g_bus) {
        MprisPlayer *p = bus_find_by_name(g_bus, g_bus->focused_player);
        for (int i = 0; !p && i < g_bus->n_players; i++)
            if (strcmp(g_bus->players[i].status, "Playing") == 0)
                p = &g_bus->players[i];
        if (!p && g_bus->n_players > 0)
            p = &g_bus->players[0];
        if (p) {
            s_copy(busname, sizeof(busname), p->busname);
            s_copy(status, sizeof(status), p->status);
        }
        bus = g_bus->bus;
    }

    if (!bus || !busname[0] || strcmp(status, "Playing") != 0)
        return;

    sd_bus_message *reply = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    int64_t pos_us = 0;
    int r = sd_bus_call_method(bus, busname, MPRIS_PATH, MPRIS_PROPS_IF, "Get", &err, &reply, "ss",
                               MPRIS_PLAYER_IF, "Position");
    sd_bus_error_free(&err);
    if (r < 0)
        return;
    sd_bus_message_read(reply, "v", "x", &pos_us);
    sd_bus_message_unref(reply);

    bool found = false;
    MprisPlayer *focused = g_bus ? bus_find_by_busname(g_bus, busname) : NULL;
    if (focused) {
        focused->position = (double)pos_us / 1000000.0;
        found = true;
    }

    if (found && has_snapshot_client(clients, n_clients)) {
        cJSON *root = build_snapshot(kind_name(KIND_PLAYER_POSITION));
        char *line = json_line(root);
        cJSON_Delete(root);
        if (!line)
            return;
        for (int i = 0; i < n_clients; i++)
            if (clients[i].snapshot)
                sock_client_queue(&clients[i], line);
        free(line);
    }
}

static volatile int g_running = 1;

static int client_find(SockClient *clients, int n_clients, int fd) {
    for (int i = 0; i < n_clients; i++)
        if (clients[i].fd == fd)
            return i;
    return -1;
}

static void client_remove(SockClient *clients, int *n_clients, int idx, int epfd) {
    epoll_ctl(epfd, EPOLL_CTL_DEL, clients[idx].fd, NULL);
    sock_client_close(&clients[idx]);
    clients[idx] = clients[--(*n_clients)];
}

void clients_epoll_update(int epfd, SockClient *clients, int n_clients) {
    for (int i = 0; i < n_clients; i++) {
        struct epoll_event ev = {0};
        ev.events = EPOLLIN;
        if (sock_client_has_pending(&clients[i]))
            ev.events |= EPOLLOUT;
        ev.data.fd = clients[i].fd;
        epoll_ctl(epfd, EPOLL_CTL_MOD, clients[i].fd, &ev);
    }
}

/* Serialize root, queue it as one line and free it. Returns false when the
 * client is gone. */
static bool queue_client_json(SockClient *client, cJSON *root) {
    char *line = json_line(root);
    cJSON_Delete(root);
    if (!line)
        return true;

    bool ok = sock_client_queue(client, line) >= 0;
    free(line);
    return ok;
}

static void bus_epoll_update(int epfd, int fd, sd_bus *bus) {
    struct epoll_event ev = {0};
    int events = sd_bus_get_events(bus);

    ev.events = EPOLLIN;
    if (events > 0 && (events & POLLOUT))
        ev.events |= EPOLLOUT;
    ev.data.fd = fd;
    epoll_ctl(epfd, EPOLL_CTL_MOD, fd, &ev);
}

/* Milliseconds until the bus timeout, -1 for none. */
static int bus_timeout_ms(sd_bus *bus) {
    uint64_t timeout;
    if (sd_bus_get_timeout(bus, &timeout) < 0 || timeout == UINT64_MAX)
        return -1;

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
    if (timeout <= now)
        return 0;

    uint64_t ms = (timeout - now) / 1000u + 1;
    return ms > INT32_MAX ? INT32_MAX : (int)ms;
}

/* Main daemon loop */

int daemon_run(void) {
    pw_init(NULL, NULL);

    /* Block signals so they arrive via signalfd. SIGPIPE must be ignored
     * to avoid process kill on sock_broadcast write to a disconnected
     * client. */
    sigset_t sigmask;
    sigemptyset(&sigmask);
    sigaddset(&sigmask, SIGINT);
    sigaddset(&sigmask, SIGTERM);
    sigaddset(&sigmask, SIGQUIT);
    sigprocmask(SIG_BLOCK, &sigmask, NULL);
    signal(SIGPIPE, SIG_IGN);

    PwDaemon pw = {0};
    g_pw = &pw;

    int sigfd = -1;
    int timer_fd = -1;
    int server_fd = -1;
    int epfd = -1;
    SockClient clients[MAX_CLIENTS];
    int n_clients = 0;
    int ret = -1;

    ServerState server = {.clients = clients, .n_clients = &n_clients, .epfd = -1};
    g_server = &server;

    BusDaemon bus = {0};

    pw.loop = pw_loop_new(NULL);
    if (!pw.loop) {
        log_err("pw_loop_new failed");
        goto err;
    }

    pw.ctx = pw_context_new(pw.loop, NULL, 0);
    if (!pw.ctx) {
        log_err("pw_context_new failed");
        goto err;
    }

    pw_loop_lock(pw.loop);
    pw.core = pw_context_connect(pw.ctx, NULL, 0);
    if (!pw.core) {
        pw_loop_unlock(pw.loop);
        log_err("pw_context_connect failed");
        goto err;
    }

    pw.registry = pw_core_get_registry(pw.core, PW_VERSION_REGISTRY, 0);
    if (!pw.registry) {
        pw_loop_unlock(pw.loop);
        log_err("pw_core_get_registry failed");
        goto err;
    }
    pw_registry_add_listener(pw.registry, &pw.registry_listener, &registry_events_daemon, &pw);
    pw_loop_unlock(pw.loop);

    /* D-Bus */
    g_bus = &bus;

    int r = sd_bus_open_user(&bus.bus);
    if (r < 0) {
        log_err("sd_bus_open_user failed: %s", strerror(-r));
        goto err;
    }

    r = sd_bus_match_signal(bus.bus, &bus.props_slot, NULL, MPRIS_PATH,
                            "org.freedesktop.DBus.Properties", "PropertiesChanged",
                            on_properties_changed, &bus);
    if (r < 0) {
        log_err("sd_bus_match_signal PropertiesChanged: %s", strerror(-r));
        goto err;
    }
    r = sd_bus_match_signal(bus.bus, &bus.name_slot, DBUS_NAME, DBUS_PATH, DBUS_NAME,
                            "NameOwnerChanged", on_name_owner_changed, &bus);
    if (r < 0) {
        log_err("sd_bus_match_signal NameOwnerChanged: %s", strerror(-r));
        goto err;
    }
    r = sd_bus_match_signal(bus.bus, &bus.switch_slot, NULL, "/org/nyq/player", "org.nyq",
                            "PlayerSwitched", on_player_switched, &bus);
    if (r < 0) {
        log_err("sd_bus_match_signal PlayerSwitched: %s", strerror(-r));
        goto err;
    }

    bus_discover_players(&bus);

    /* The PipeWire loop is driven from the epoll loop below (via
     * pw_loop_get_fd + pw_loop_iterate), so no PW events dispatch until
     * epoll runs -- after the startup D-Bus round-trips above. */

    /* Socket */
    server_fd = sock_server_init();
    if (server_fd < 0)
        goto err;

    /* epoll */
    epfd = epoll_create1(0);
    if (epfd < 0) {
        perror("nyq: epoll_create1");
        goto err;
    }

    server.epfd = epfd;

    struct epoll_event ev = {0};
    int pw_fd = pw_loop_get_fd(pw.loop);
    ev.events = EPOLLIN;
    ev.data.fd = pw_fd;
    epoll_ctl(epfd, EPOLL_CTL_ADD, pw_fd, &ev);

    int bus_fd = sd_bus_get_fd(bus.bus);
    ev.events = EPOLLIN;
    ev.data.fd = bus_fd;
    epoll_ctl(epfd, EPOLL_CTL_ADD, bus_fd, &ev);
    bus_epoll_update(epfd, bus_fd, bus.bus);

    ev.events = EPOLLIN;
    ev.data.fd = server_fd;
    epoll_ctl(epfd, EPOLL_CTL_ADD, server_fd, &ev);

    /* Signal delivery via signalfd (PW pattern: pw_loop_add_signal uses
     * signalfd + sigprocmask internally). Signals were blocked early above
     * so the signalfd is the only delivery path. */
    sigfd = signalfd(-1, &sigmask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (sigfd < 0) {
        log_err("signalfd: %s", strerror(errno));
        goto err;
    }

    ev.events = EPOLLIN;
    ev.data.fd = sigfd;
    epoll_ctl(epfd, EPOLL_CTL_ADD, sigfd, &ev);

    /* 1 Hz position tick for progress bars */
    timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (timer_fd < 0) {
        log_err("timerfd_create: %s", strerror(errno));
        goto err;
    }
    struct itimerspec tick = {.it_interval = {1, 0}, .it_value = {1, 0}};
    timerfd_settime(timer_fd, 0, &tick, NULL);
    ev.events = EPOLLIN;
    ev.data.fd = timer_fd;
    epoll_ctl(epfd, EPOLL_CTL_ADD, timer_fd, &ev);

    log_info("daemon started");

    struct epoll_event events[16];
    pw_loop_enter(pw.loop);
    while (g_running) {
        int n = epoll_wait(epfd, events, 16, bus_timeout_ms(bus.bus));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }

        if (n == 0) {
            /* sd-bus timeout expired */
            while (sd_bus_process(bus.bus, NULL) > 0) {
            }
            bus_epoll_update(epfd, bus_fd, bus.bus);
            bus_flush_pending_fetches(&bus);
            continue;
        }

        for (int i = 0; i < n; i++) {
            int fd = events[i].data.fd;

            if (fd == pw_fd) {
                int res;
                do {
                    res = pw_loop_iterate(pw.loop, 0);
                } while (res > 0 && pw_loop_check(pw.loop) > 0);
                if (res < 0 && res != -EINTR)
                    log_warn("pw_loop_iterate: %s", strerror(-res));
                bus_flush_pending_fetches(&bus);

            } else if (fd == bus_fd) {
                while (sd_bus_process(bus.bus, NULL) > 0) {
                }
                bus_epoll_update(epfd, bus_fd, bus.bus);
                bus_flush_pending_fetches(&bus);

            } else if (fd == sigfd) {
                struct signalfd_siginfo info;
                ssize_t nr = read(sigfd, &info, sizeof(info));
                (void)nr;
                g_running = 0;

            } else if (fd == timer_fd) {
                uint64_t ticks;
                ssize_t nr = read(timer_fd, &ticks, sizeof(ticks));
                (void)nr;
                refresh_position(clients, n_clients);

            } else if (fd == server_fd) {
                int cfd = sock_server_accept(server_fd);
                if (cfd < 0)
                    continue;
                if (n_clients >= MAX_CLIENTS) {
                    close(cfd);
                    continue;
                }

                int ci = n_clients++;
                sock_client_init(&clients[ci], cfd);

                struct epoll_event cev = {0};
                cev.events = EPOLLIN;
                cev.data.fd = cfd;
                epoll_ctl(epfd, EPOLL_CTL_ADD, cfd, &cev);

                /* Send current state to the newly connected client */
                bool alive = true;
                pw_loop_lock(pw.loop);
                for (int j = 0; j < pw.n_sinks && alive; j++) {
                    if (pw.sinks[j].base.id == 0)
                        continue;
                    DaemonSink *sk = &pw.sinks[j];
                    bool is_def = strcmp(sk->name, pw.default_name) == 0;
                    alive = queue_client_json(&clients[ci], sink_to_json(sk, is_def));
                }
                for (int j = 0; j < pw.n_streams && alive; j++) {
                    if (pw.streams[j].base.id == 0)
                        continue;
                    alive =
                        queue_client_json(&clients[ci], stream_to_json(&pw.streams[j], "added"));
                }
                pw_loop_unlock(pw.loop);

                for (int j = 0; j < bus.n_players && alive; j++)
                    alive = queue_client_json(&clients[ci], player_to_json(&bus.players[j]));

                if (!alive)
                    client_remove(clients, &n_clients, ci, epfd);
                clients_epoll_update(epfd, clients, n_clients);

            } else {
                int ci = client_find(clients, n_clients, fd);
                if (ci < 0)
                    continue;

                if (events[i].events & (EPOLLIN | EPOLLHUP | EPOLLERR)) {
                    char drain[256];
                    ssize_t nr = recv(fd, drain, sizeof(drain) - 1, MSG_DONTWAIT);
                    bool dead =
                        nr == 0 ||
                        (nr < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) ||
                        (events[i].events & (EPOLLHUP | EPOLLERR));
                    if (nr > 0) {
                        drain[nr] = '\0';
                        if (!clients[ci].snapshot && strstr(drain, "snapshot")) {
                            clients[ci].snapshot = true;
                            cJSON *root = build_snapshot(kind_name(KIND_SNAPSHOT));
                            char *line = json_line(root);
                            cJSON_Delete(root);
                            if (line) {
                                sock_client_queue(&clients[ci], line);
                                free(line);
                            }
                        }
                        if (strncmp(drain, "refresh\n", 8) == 0 &&
                            has_snapshot_client(clients, n_clients)) {
                            cJSON *root = build_snapshot(kind_name(KIND_STREAM_SWITCH));
                            char *line = json_line(root);
                            cJSON_Delete(root);
                            if (line) {
                                sock_broadcast_snapshot(clients, &n_clients, line);
                                free(line);
                            }
                        }
                        {
                            int fdir = 0;
                            char *fname = NULL;
                            if (strncmp(drain, "cycle-next\n", 11) == 0)
                                fdir = +1;
                            else if (strncmp(drain, "cycle-prev\n", 11) == 0)
                                fdir = -1;
                            else if (strncmp(drain, "focus ", 6) == 0) {
                                fname = drain + 6;
                                fname[strcspn(fname, "\r\n")] = '\0';
                            }
                            if (fdir || fname) {
                                char *line = daemon_focus_request(&pw, fdir, fname);
                                if (line) {
                                    sock_client_queue(&clients[ci], line);
                                    free(line);
                                }
                                if (has_snapshot_client(clients, n_clients)) {
                                    cJSON *root = build_snapshot(kind_name(KIND_STREAM_SWITCH));
                                    char *sline = json_line(root);
                                    cJSON_Delete(root);
                                    if (sline) {
                                        sock_broadcast_snapshot(clients, &n_clients, sline);
                                        free(sline);
                                    }
                                }
                            }
                        }
                        if (strncmp(drain, "sink ", 5) == 0 ||
                            strncmp(drain, "app-volume", 10) == 0 ||
                            strncmp(drain, "app-mute", 8) == 0 ||
                            strncmp(drain, "app-move", 8) == 0) {
                            char *line = daemon_apply_request(&pw, drain);
                            if (line) {
                                sock_client_queue(&clients[ci], line);
                                free(line);
                            }
                        }
                        if (strncmp(drain, "player ", 7) == 0) {
                            char *line = daemon_player_request(&pw, drain + 7);
                            if (line) {
                                sock_client_queue(&clients[ci], line);
                                free(line);
                            }
                        }
                    }
                    if (dead) {
                        client_remove(clients, &n_clients, ci, epfd);
                        continue;
                    }
                }

                if (events[i].events & EPOLLOUT) {
                    if (sock_client_flush(&clients[ci]) < 0) {
                        client_remove(clients, &n_clients, ci, epfd);
                        continue;
                    }
                    if (!sock_client_has_pending(&clients[ci])) {
                        struct epoll_event cev = {0};
                        cev.events = EPOLLIN;
                        cev.data.fd = fd;
                        epoll_ctl(epfd, EPOLL_CTL_MOD, fd, &cev);
                    }
                }
            }
        }
    }

    pw_loop_leave(pw.loop);

    log_info("daemon stopping");
    ret = 0;
    goto cleanup;

err:
    ret = -1;

cleanup:
    for (int i = 0; i < n_clients; i++)
        sock_client_close(&clients[i]);
    if (sigfd >= 0)
        close(sigfd);
    if (timer_fd >= 0)
        close(timer_fd);
    if (server_fd >= 0)
        close(server_fd);
    if (epfd >= 0)
        close(epfd);
    g_bus = NULL;

    sd_bus_slot_unref(bus.props_slot);
    sd_bus_slot_unref(bus.name_slot);
    sd_bus_slot_unref(bus.switch_slot);
    sd_bus_unref(bus.bus);

    if (pw.loop) {
        pw_loop_lock(pw.loop);
        if (pw.core) {
            for (int i = 0; i < pw.n_sinks; i++) {
                if (pw.sinks[i].base.node)
                    pw_proxy_destroy((struct pw_proxy *)pw.sinks[i].base.node);
                if (pw.sinks[i].device)
                    pw_proxy_destroy((struct pw_proxy *)pw.sinks[i].device);
            }
            for (int i = 0; i < pw.n_streams; i++) {
                if (pw.streams[i].base.node)
                    pw_proxy_destroy((struct pw_proxy *)pw.streams[i].base.node);
            }
            if (pw.metadata) {
                spa_hook_remove(&pw.metadata_listener);
                pw_proxy_destroy((struct pw_proxy *)pw.metadata);
            }
            if (pw.registry) {
                spa_hook_remove(&pw.registry_listener);
                pw_proxy_destroy((struct pw_proxy *)pw.registry);
            }
            pw_core_disconnect(pw.core);
        }
        pw_loop_unlock(pw.loop);
        if (pw.ctx)
            pw_context_destroy(pw.ctx);
        pw_loop_destroy(pw.loop);
    }
    pw_deinit();

    return ret;
}
