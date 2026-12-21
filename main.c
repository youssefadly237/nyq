#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>

#include "pw.h"
#include "mpris.h"
#include "daemon.h"
#include "sock.h"

static void usage(void) {
    fprintf(stderr,
            "usage: nyq <command> [args]\n"
            "\n"
            "  daemon\n"
            "  listen [--type sink|player] [--player NAME] [--event KIND,...]\n"
            "         [--snapshot] [--reconnect]\n"
            "\n"
            "  sink status|vol-up|vol-down|mute|next|prev\n"
            "\n"
            "  app volume [NAME] [LEVEL|+/-DELTA]\n"
            "  app mute [NAME] [on|off|toggle]\n"
            "  app move [NAME] SINK\n"
            "  app cycle-next|cycle-prev\n"
            "  (NAME defaults to the focused player)\n"
            "\n"
            "  player [--player=LIST] [--ignore-player=LIST] [--all-players] <verb> [args]\n"
            "         [--format=TEMPLATE]\n"
            "\n"
            "  player verbs:\n"
            "    list\n"
            "    status\n"
            "    play|pause|play-pause|stop\n"
            "    next|prev\n"
            "    position\n"
            "    seek|seek-abs OFFSET\n"
            "    volume [LEVEL|+/-DELTA]\n"
            "    vol-up|vol-down\n"
            "    loop [None|Track|Playlist]\n"
            "    shuffle [on|off]\n"
            "    open URI\n"
            "    metadata [KEY...]\n"
            "    cycle-next|cycle-prev\n"
            "\n"
            "LIST is a comma-separated player list; %%any matches the rest.\n");
}

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000};
    nanosleep(&ts, NULL);
}

/* Send a request to a running daemon. Half-close and wait for it to drop
 * us: closing right after the write makes the daemon's initial-state write
 * fail and it would discard our request with the fd. */
static void notify_daemon(const char *msg) {
    int fd = sock_client_connect();
    if (fd < 0)
        return;

    if (write(fd, msg, strlen(msg)) < 0) {
        close(fd);
        return;
    }
    shutdown(fd, SHUT_WR);

    char buf[64];
    while (read(fd, buf, sizeof(buf)) > 0) {
    }
    close(fd);
}

/* Shared state changed outside the daemon: let it re-broadcast. */
static void notify_daemon_refresh(void) {
    notify_daemon("refresh\n");
}

/* The default sink changed: metadata updates are not broadcast to other
 * clients, so ask the daemon to re-read them. */
static void notify_daemon_sink(void) {
    notify_daemon("refresh-sink\n");
}

static int cmd_listen(int argc, char *argv[]) {
    const char *type_filter = NULL;
    const char *player_filter = NULL;
    bool snapshot = false;
    bool reconnect = false;
    const char *event_filter = NULL;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--type") == 0 && i + 1 < argc)
            type_filter = argv[++i];
        else if (strncmp(argv[i], "--type=", 7) == 0)
            type_filter = argv[i] + 7;
        else if (strcmp(argv[i], "--player") == 0 && i + 1 < argc)
            player_filter = argv[++i];
        else if (strncmp(argv[i], "--player=", 9) == 0)
            player_filter = argv[i] + 9;
        else if (strncmp(argv[i], "--event=", 8) == 0)
            event_filter = argv[i] + 8;
        else if (strcmp(argv[i], "--event") == 0 && i + 1 < argc)
            event_filter = argv[++i];
        else if (strcmp(argv[i], "--snapshot") == 0)
            snapshot = true;
        else if (strcmp(argv[i], "--reconnect") == 0)
            reconnect = true;
    }

    while (1) {
        int fd = sock_client_connect();
        if (fd < 0) {
            int err = -fd;
            if (!reconnect) {
                if (err != EINVAL)
                    fprintf(stderr,
                            "nyq: cannot connect to daemon: %s\n"
                            "nyq: is 'nyq daemon' running?\n",
                            strerror(err));
                return 1;
            }
            /* only transient failures are worth retrying */
            if (err != ECONNREFUSED && err != ENOENT && err != EAGAIN && err != EINTR)
                return 1;
            sleep_ms(1000);
            continue;
        }

        sock_client_listen(fd, type_filter, player_filter, event_filter, snapshot);
        close(fd);

        if (!reconnect)
            return 0;
        sleep_ms(500);
    }
}

static int cmd_sink(int argc, char *argv[]) {
    if (argc < 3) {
        usage();
        return 1;
    }

    const char *verb = argv[2];
    if (strcmp(verb, "status") == 0)
        return pw_oneshot_status();
    if (strcmp(verb, "vol-up") == 0)
        return pw_oneshot_vol_up();
    if (strcmp(verb, "vol-down") == 0)
        return pw_oneshot_vol_down();
    if (strcmp(verb, "mute") == 0)
        return pw_oneshot_mute();
    if (strcmp(verb, "next") == 0 || strcmp(verb, "prev") == 0) {
        int r = strcmp(verb, "next") == 0 ? pw_oneshot_sink_next() : pw_oneshot_sink_prev();
        if (r == 0)
            notify_daemon_sink();
        return r;
    }

    fprintf(stderr, "nyq: unknown sink command: %s\n", verb);
    return 1;
}

/* True when s parses fully as a number ("0.5", "+0.05", "-0.05"). */
static bool is_number(const char *s) {
    char *end = NULL;
    if (!s || !s[0])
        return false;
    strtod(s, &end);
    return end && *end == '\0';
}

static bool is_mute_mode(const char *s) {
    return s && (strcmp(s, "on") == 0 || strcmp(s, "off") == 0 || strcmp(s, "toggle") == 0 ||
                 strcmp(s, "1") == 0 || strcmp(s, "0") == 0);
}

static int cmd_app(int argc, char *argv[]) {
    if (argc < 3) {
        usage();
        return 1;
    }

    const char *verb = argv[2];
    const char *a1 = argc >= 4 ? argv[3] : NULL;
    const char *a2 = argc >= 5 ? argv[4] : NULL;

    if (strcmp(verb, "cycle-next") == 0 || strcmp(verb, "cycle-prev") == 0) {
        int r = pw_app_cycle(strcmp(verb, "cycle-next") == 0 ? +1 : -1);
        if (r == 0)
            notify_daemon_refresh();
        return r;
    }

    const char *name = NULL;
    const char *value = NULL;

    if (strcmp(verb, "volume") == 0) {
        if (is_number(a1)) {
            value = a1;
            name = a2;
        } else {
            name = a1;
            value = a2;
        }
    } else if (strcmp(verb, "mute") == 0) {
        if (is_mute_mode(a1)) {
            value = a1;
            name = a2;
        } else {
            name = a1;
            value = a2;
        }
    } else if (strcmp(verb, "move") == 0) {
        if (a2) {
            name = a1;
            value = a2;
        } else {
            value = a1;
        }
        if (!value) {
            fprintf(stderr, "nyq: app move needs a sink\n");
            return 1;
        }
    } else {
        fprintf(stderr, "nyq: unknown app command: %s\n", verb);
        return 1;
    }

    char focused[256] = {0};
    if (!name) {
        /* the cycled stream wins, then the focused player */
        if (pw_focused_stream(focused, sizeof(focused)) < 0)
            mpris_state_read(focused, sizeof(focused));
        name = focused;
    }
    if (!name[0]) {
        fprintf(stderr, "nyq: no focused player\n");
        return 1;
    }

    if (strcmp(verb, "volume") == 0) {
        bool has_value = value != NULL;
        bool relative = has_value && (value[0] == '+' || value[0] == '-');
        return pw_app_volume(name, has_value, relative, has_value ? strtod(value, NULL) : 0);
    }
    if (strcmp(verb, "move") == 0) {
        if (strcmp(value, "--next") == 0 || strcmp(value, "next") == 0)
            return pw_app_move(name, +1, NULL);
        if (strcmp(value, "--prev") == 0 || strcmp(value, "prev") == 0)
            return pw_app_move(name, -1, NULL);
        return pw_app_move(name, 0, value);
    }

    int mode = -1;
    if (value) {
        if (strcmp(value, "on") == 0 || strcmp(value, "1") == 0)
            mode = 1;
        else if (strcmp(value, "off") == 0 || strcmp(value, "0") == 0)
            mode = 0;
    }
    return pw_app_mute(name, mode);
}

static int cmd_player(int argc, char *argv[]) {
    MprisSelection sel = {0};
    const char *format = NULL;
    char *rest[32];
    int nrest = 0;

    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--all-players") == 0) {
            sel.all = true;
        } else if (strncmp(a, "--player=", 9) == 0) {
            sel.player = a + 9;
        } else if (strcmp(a, "--player") == 0 && i + 1 < argc) {
            sel.player = argv[++i];
        } else if (strncmp(a, "--ignore-player=", 16) == 0) {
            sel.ignore = a + 16;
        } else if (strcmp(a, "--ignore-player") == 0 && i + 1 < argc) {
            sel.ignore = argv[++i];
        } else if (strncmp(a, "--format=", 9) == 0) {
            format = a + 9;
        } else if (strcmp(a, "--format") == 0 && i + 1 < argc) {
            format = argv[++i];
        } else if (nrest < (int)(sizeof(rest) / sizeof(rest[0]))) {
            rest[nrest++] = argv[i];
        }
    }

    if (nrest == 0) {
        usage();
        return 1;
    }

    mpris_set_format(format);

    const char *verb = rest[0];
    const char *a1 = nrest >= 2 ? rest[1] : NULL;

    if (strcmp(verb, "list") == 0)
        return mpris_list_players();
    if (strcmp(verb, "status") == 0)
        return mpris_oneshot_status(&sel);
    if (strcmp(verb, "play") == 0)
        return mpris_oneshot_play(&sel);
    if (strcmp(verb, "pause") == 0)
        return mpris_oneshot_pause(&sel);
    if (strcmp(verb, "play-pause") == 0)
        return mpris_oneshot_play_pause(&sel);
    if (strcmp(verb, "stop") == 0)
        return mpris_oneshot_stop(&sel);
    if (strcmp(verb, "next") == 0)
        return mpris_oneshot_track_next(&sel);
    if (strcmp(verb, "prev") == 0)
        return mpris_oneshot_track_prev(&sel);
    if (strcmp(verb, "position") == 0)
        return mpris_oneshot_position(&sel);
    if (strcmp(verb, "seek") == 0)
        return mpris_oneshot_seek(&sel, a1);
    if (strcmp(verb, "seek-abs") == 0)
        return mpris_oneshot_seek_abs(&sel, a1);
    if (strcmp(verb, "volume") == 0)
        return mpris_oneshot_volume(&sel, a1);
    if (strcmp(verb, "vol-up") == 0)
        return mpris_oneshot_vol_up(&sel);
    if (strcmp(verb, "vol-down") == 0)
        return mpris_oneshot_vol_down(&sel);
    if (strcmp(verb, "loop") == 0)
        return mpris_oneshot_loop(&sel, a1);
    if (strcmp(verb, "shuffle") == 0)
        return mpris_oneshot_shuffle(&sel, a1);
    if (strcmp(verb, "open") == 0)
        return mpris_oneshot_open(&sel, a1);
    if (strcmp(verb, "metadata") == 0)
        return mpris_oneshot_metadata(&sel, nrest - 1, rest + 1);
    if (strcmp(verb, "cycle-next") == 0)
        return mpris_oneshot_cycle_next();
    if (strcmp(verb, "cycle-prev") == 0)
        return mpris_oneshot_cycle_prev();

    fprintf(stderr, "nyq: unknown player command: %s\n", verb);
    return 1;
}

int main(int argc, char *argv[]) {
    if (argc < 2) {
        usage();
        return 1;
    }

    const char *cmd = argv[1];

    if (strcmp(cmd, "daemon") == 0) {
        int r = daemon_run();
        sock_cleanup();
        return r;
    }
    if (strcmp(cmd, "listen") == 0)
        return cmd_listen(argc, argv);
    if (strcmp(cmd, "sink") == 0)
        return cmd_sink(argc, argv);
    if (strcmp(cmd, "player") == 0)
        return cmd_player(argc, argv);
    if (strcmp(cmd, "app") == 0)
        return cmd_app(argc, argv);

    fprintf(stderr, "nyq: unknown command: %s\n", cmd);
    usage();
    return 1;
}
