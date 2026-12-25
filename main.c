#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>

#include "pw.h"
#include "util.h"
#include "format.h"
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
            "  sink status|vol-up|vol-down|vol-set LEVEL|mute|next|prev\n"
            "  sink set-default NAME\n"
            "\n"
            "  app volume [NAME] [LEVEL|+/-DELTA]\n"
            "  app mute [NAME] [on|off|toggle]\n"
            "  app move [NAME] SINK|--next|--prev|--default\n"
            "  (NAME defaults to the focused app)\n"
            "\n"
            "  cycle-next|cycle-prev\n"
            "  focus NAME\n"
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
            "\n"
            "LIST is a comma-separated player list; %%any matches the rest.\n");
}

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000};
    nanosleep(&ts, NULL);
}

/* Returns the command exit code, or -1 when the daemon is unreachable. */
static int try_daemon(const char *request) {
    char reply[8192];
    int sr = sock_daemon_request(request, reply, sizeof(reply));
    if (sr == -1)
        return -1;
    if (sr < 0) {
        fprintf(stderr, "nyq: daemon request failed\n");
        return 1;
    }
    if (strstr(reply, "\"error\"")) {
        fprintf(stderr, "%s\n", reply);
        return 1;
    }
    puts(reply);
    return 0;
}

static int cmd_daemon_request(const char *request) {
    int r = try_daemon(request);
    if (r < 0) {
        fprintf(stderr, "nyq: daemon not running\n");
        return 1;
    }
    return r;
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
    bool needs_arg = strcmp(verb, "set-default") == 0 || strcmp(verb, "vol-set") == 0;
    if (needs_arg && argc < 4) {
        fprintf(stderr, "nyq: sink %s needs an argument\n", verb);
        return 1;
    }

    {
        char request[320];
        if (needs_arg)
            snprintf(request, sizeof(request), "sink %s %s\n", verb, argv[3]);
        else
            snprintf(request, sizeof(request), "sink %s\n", verb);
        int r = try_daemon(request);
        if (r >= 0)
            return r;
    }

    fprintf(stderr, "nyq: daemon not running\n");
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
        const char *pos[2] = {NULL, NULL};
        int npos = 0;
        const char *args[2] = {a1, a2};

        for (int i = 0; i < 2; i++) {
            if (!args[i])
                continue;
            if (strcmp(args[i], "--next") == 0 || strcmp(args[i], "--prev") == 0 ||
                strcmp(args[i], "--default") == 0)
                value = args[i];
            else if (npos < 2)
                pos[npos++] = args[i];
        }
        if (value && npos > 1) {
            fprintf(stderr, "nyq: app move: sink argument with %s\n", value);
            return 1;
        }
        if (!value) {
            if (!pos[0]) {
                fprintf(stderr, "nyq: app move needs a sink\n");
                return 1;
            }
            name = pos[0];
            value = pos[1];
        } else {
            name = pos[0];
        }
    } else {
        fprintf(stderr, "nyq: unknown app command: %s\n", verb);
        return 1;
    }

    {
        const char *op = strcmp(verb, "volume") == 0 ? "app-volume"
                         : strcmp(verb, "mute") == 0 ? "app-mute"
                                                     : "app-move";
        const char *arg = value;
        if (strcmp(verb, "mute") == 0) {
            if (value && (strcmp(value, "on") == 0 || strcmp(value, "1") == 0))
                arg = "on";
            else if (value && (strcmp(value, "off") == 0 || strcmp(value, "0") == 0))
                arg = "off";
            else
                arg = "toggle";
        }
        char request[512];
        snprintf(request, sizeof(request), "%s %s %s\n", op, name ? name : "-", arg ? arg : "");
        int r = try_daemon(request);
        if (r >= 0)
            return r;
        fprintf(stderr, "nyq: daemon not running%s\n", name ? "" : " (needed for the focused app)");
        return 1;
    }
}

static void print_formatted(const char *format, cJSON *ctx) {
    char *line = format_render(format, ctx);
    if (line) {
        puts(line);
        free(line);
    }
}

static int cmd_player(int argc, char *argv[]) {
    const char *format = NULL;
    char request[1024];
    size_t off = snprintf(request, sizeof(request), "player");
    bool any = false;

    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        if (strncmp(a, "--format=", 9) == 0) {
            format = a + 9;
            continue;
        }
        if (strcmp(a, "--format") == 0) {
            if (i + 1 < argc)
                format = argv[++i];
            continue;
        }
        any = true;
        int w = snprintf(request + off, sizeof(request) - off, " %s", a);
        if (w < 0 || (size_t)w >= sizeof(request) - off) {
            fprintf(stderr, "nyq: player command too long\n");
            return 1;
        }
        off += (size_t)w;
    }
    if (!any) {
        usage();
        return 1;
    }
    snprintf(request + off, sizeof(request) - off, "\n");

    char reply[8192];
    int sr = sock_daemon_request(request, reply, sizeof(reply));
    if (sr == -1) {
        fprintf(stderr, "nyq: daemon not running (needed for player commands)\n");
        return 1;
    }
    if (sr < 0) {
        fprintf(stderr, "nyq: daemon request failed\n");
        return 1;
    }
    if (strstr(reply, "\"type\":\"error\"")) {
        fprintf(stderr, "%s\n", reply);
        return 1;
    }
    if (format) {
        cJSON *root = cJSON_Parse(reply);
        if (root) {
            cJSON *players = cJSON_GetObjectItemCaseSensitive(root, "players");
            cJSON *meta = cJSON_GetObjectItemCaseSensitive(root, "metadata");
            if (cJSON_IsArray(root)) {
                cJSON *it;
                cJSON_ArrayForEach(it, root) print_formatted(format, it);
            } else if (cJSON_IsArray(players)) {
                cJSON *it;
                cJSON_ArrayForEach(it, players) {
                    if (cJSON_IsString(it)) {
                        cJSON *ctx = cJSON_CreateObject();
                        cJSON_AddStringToObject(ctx, "name", it->valuestring);
                        print_formatted(format, ctx);
                        cJSON_Delete(ctx);
                    } else {
                        print_formatted(format, it);
                    }
                }
            } else if (meta && cJSON_IsObject(meta)) {
                cJSON *ctx = cJSON_Duplicate(meta, true);
                cJSON *name = cJSON_GetObjectItemCaseSensitive(root, "name");
                if (name)
                    cJSON_AddStringToObject(ctx, "name", name->valuestring);
                cJSON *len = cJSON_GetObjectItemCaseSensitive(meta, "mpris:length");
                if (cJSON_IsNumber(len))
                    cJSON_AddNumberToObject(ctx, "length", len->valuedouble / 1000000.0);
                cJSON *mi = NULL;
                cJSON_ArrayForEach(mi, meta) {
                    const char *colon = mi->string ? strchr(mi->string, ':') : NULL;
                    if (colon && !cJSON_GetObjectItemCaseSensitive(ctx, colon + 1))
                        cJSON_AddItemToObject(ctx, colon + 1, cJSON_Duplicate(mi, true));
                }
                print_formatted(format, ctx);
                cJSON_Delete(ctx);
            } else {
                print_formatted(format, root);
            }
            cJSON_Delete(root);
            return 0;
        }
    }
    puts(reply);
    return 0;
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
    if (strcmp(cmd, "cycle-next") == 0)
        return cmd_daemon_request("cycle-next\n");
    if (strcmp(cmd, "cycle-prev") == 0)
        return cmd_daemon_request("cycle-prev\n");
    if (strcmp(cmd, "focus") == 0) {
        if (argc < 3) {
            usage();
            return 1;
        }
        char request[320];
        snprintf(request, sizeof(request), "focus %s\n", argv[2]);
        return cmd_daemon_request(request);
    }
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
