#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "pw.h"
#include "mpris.h"
#include "daemon.h"
#include "sock.h"

static void usage(void) {
    fprintf(stderr, "usage: nyq <command> [args]\n"
                    "\n"
                    "  daemon\n"
                    "  listen [--type sink|player] [--player NAME]\n"
                    "\n"
                    "  sink status|vol-up|vol-down|mute|next|prev\n"
                    "\n"
                    "  player status|play|pause|play-pause|stop|next|prev [NAME]\n"
                    "  player position [NAME]\n"
                    "  player seek|seek-abs OFFSET [NAME]\n"
                    "  player volume [LEVEL|+/-DELTA] [NAME]\n"
                    "  player vol-up|vol-down [NAME]\n"
                    "  player loop [None|Track|Playlist] [NAME]\n"
                    "  player shuffle [on|off] [NAME]\n"
                    "  player open URI [NAME]\n"
                    "  player metadata [NAME] [KEY...]\n"
                    "  player cycle-next|cycle-prev\n"
                    "\n"
                    "NAME is an optional partial match against the player name.\n");
}

static int cmd_listen(int argc, char *argv[]) {
    const char *type_filter = NULL;
    const char *player_filter = NULL;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--type") == 0 && i + 1 < argc)
            type_filter = argv[++i];
        else if (strcmp(argv[i], "--player") == 0 && i + 1 < argc)
            player_filter = argv[++i];
    }

    int fd = sock_client_connect();
    if (fd < 0)
        return 1;

    sock_client_listen(fd, type_filter, player_filter);
    close(fd);
    return 0;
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
    if (strcmp(verb, "next") == 0)
        return pw_oneshot_sink_next();
    if (strcmp(verb, "prev") == 0)
        return pw_oneshot_sink_prev();

    fprintf(stderr, "nyq: unknown sink command: %s\n", verb);
    return 1;
}

static int cmd_player(int argc, char *argv[]) {
    if (argc < 3) {
        usage();
        return 1;
    }

    const char *verb = argv[2];
    const char *a1 = argc >= 4 ? argv[3] : NULL;
    const char *a2 = argc >= 5 ? argv[4] : NULL;

    if (strcmp(verb, "status") == 0)
        return mpris_oneshot_status(a1);
    if (strcmp(verb, "play") == 0)
        return mpris_oneshot_play(a1);
    if (strcmp(verb, "pause") == 0)
        return mpris_oneshot_pause(a1);
    if (strcmp(verb, "play-pause") == 0)
        return mpris_oneshot_play_pause(a1);
    if (strcmp(verb, "stop") == 0)
        return mpris_oneshot_stop(a1);
    if (strcmp(verb, "next") == 0)
        return mpris_oneshot_track_next(a1);
    if (strcmp(verb, "prev") == 0)
        return mpris_oneshot_track_prev(a1);
    if (strcmp(verb, "position") == 0)
        return mpris_oneshot_position(a1);
    if (strcmp(verb, "seek") == 0)
        return mpris_oneshot_seek(a1, a2);
    if (strcmp(verb, "seek-abs") == 0)
        return mpris_oneshot_seek_abs(a1, a2);
    if (strcmp(verb, "volume") == 0)
        return mpris_oneshot_volume(a1, a2);
    if (strcmp(verb, "vol-up") == 0)
        return mpris_oneshot_vol_up(a1);
    if (strcmp(verb, "vol-down") == 0)
        return mpris_oneshot_vol_down(a1);
    if (strcmp(verb, "loop") == 0)
        return mpris_oneshot_loop(a1, a2);
    if (strcmp(verb, "shuffle") == 0)
        return mpris_oneshot_shuffle(a1, a2);
    if (strcmp(verb, "open") == 0)
        return mpris_oneshot_open(a1, a2);
    if (strcmp(verb, "metadata") == 0)
        return mpris_oneshot_metadata(argc - 3, argv + 3);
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

    fprintf(stderr, "nyq: unknown command: %s\n", cmd);
    usage();
    return 1;
}
