#include "mpris.h"
#include "util.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <stdlib.h>

#include <cJSON.h>
#include <systemd/sd-bus.h>

#define MPRIS_PREFIX "org.mpris.MediaPlayer2."
#define MPRIS_PATH "/org/mpris/MediaPlayer2"
#define MPRIS_PLAYER_IF "org.mpris.MediaPlayer2.Player"
#define MPRIS_PROPS_IF "org.freedesktop.DBus.Properties"
#define DBUS_NAME "org.freedesktop.DBus"
#define DBUS_PATH "/org/freedesktop/DBus"

/* State file */

const char *mpris_state_path(void) {
    static char path[256];
    if (path[0])
        return path;
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (!runtime)
        return NULL;
    snprintf(path, sizeof(path), "%s/nyq.state", runtime);
    return path;
}

void mpris_state_write(const char *player_name) {
    const char *path = mpris_state_path();
    if (!path)
        return;
    FILE *f = fopen(path, "w");
    if (!f)
        return;
    fprintf(f, "%s\n", player_name ? player_name : "");
    fclose(f);
}

void mpris_state_read(char *buf, int len) {
    buf[0] = '\0';
    const char *path = mpris_state_path();
    if (!path)
        return;
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    if (fgets(buf, len, f)) {
        /* strip newline */
        int l = strlen(buf);
        if (l > 0 && buf[l - 1] == '\n')
            buf[l - 1] = '\0';
    }
    fclose(f);
}

void mpris_short_name(const char *busname, char *buf, size_t len) {
    const char *p = busname;
    if (strncmp(p, MPRIS_PREFIX, strlen(MPRIS_PREFIX)) == 0)
        p += strlen(MPRIS_PREFIX);

    s_copy(buf, len, p);
    char *dot = strrchr(buf, '.');
    if (dot && strncmp(dot, ".instance", 9) == 0)
        *dot = '\0';
}

/* 3 = exact, 2 = dot-component prefix, 1 = substring, 0 = no match */
int mpris_match_rank(const char *player, const char *name) {
    if (!name || !name[0])
        return 3;
    if (strcasecmp(player, name) == 0)
        return 3;

    size_t plen = strlen(player);
    size_t nlen = strlen(name);
    if (nlen < plen && strncasecmp(player, name, nlen) == 0 && player[nlen] == '.')
        return 2;
    if (plen < nlen && strncasecmp(name, player, plen) == 0 && name[plen] == '.')
        return 2;
    if (strcasestr(player, name))
        return 1;
    return 0;
}

/* Resolve player name -> full bus name */

int mpris_resolve_player(sd_bus *bus, const char *name, char *buf, size_t len) {
    sd_bus_message *reply = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    int r;

    r = sd_bus_call_method(bus, DBUS_NAME, DBUS_PATH, DBUS_NAME, "ListNames", &err, &reply, NULL);
    if (r < 0) {
        fprintf(stderr, "nyq: ListNames failed: %s\n", err.message);
        sd_bus_error_free(&err);
        return -1;
    }

    r = sd_bus_message_enter_container(reply, 'a', "s");
    if (r < 0) {
        sd_bus_message_unref(reply);
        return -1;
    }

    const char *bname;
    int best = 0;
    while (sd_bus_message_read_basic(reply, 's', &bname) > 0) {
        if (strncmp(bname, MPRIS_PREFIX, strlen(MPRIS_PREFIX)) != 0)
            continue;
        const char *player = bname + strlen(MPRIS_PREFIX);
        int rank = mpris_match_rank(player, name);
        if (rank > best) {
            best = rank;
            s_copy(buf, len, bname);
            if (rank == 3)
                break;
        }
    }
    sd_bus_message_exit_container(reply);
    sd_bus_message_unref(reply);
    return best > 0 ? 0 : -1;
}

/* List active players (Playing or Paused) */

int mpris_list_active_players(sd_bus *bus, const char *filter, MprisPlayer *out, int max) {
    sd_bus_message *reply = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    int r, count = 0;

    r = sd_bus_call_method(bus, DBUS_NAME, DBUS_PATH, DBUS_NAME, "ListNames", &err, &reply, NULL);
    if (r < 0) {
        sd_bus_error_free(&err);
        return 0;
    }

    r = sd_bus_message_enter_container(reply, 'a', "s");
    if (r < 0) {
        sd_bus_message_unref(reply);
        return 0;
    }

    const char *bname;
    while (sd_bus_message_read_basic(reply, 's', &bname) > 0 && count < max) {
        if (strncmp(bname, MPRIS_PREFIX, strlen(MPRIS_PREFIX)) != 0)
            continue;
        if (filter && mpris_match_rank(bname + strlen(MPRIS_PREFIX), filter) == 0)
            continue;

        /* check status */
        sd_bus_message *sreply = NULL;
        sd_bus_error serr = SD_BUS_ERROR_NULL;
        r = sd_bus_call_method(bus, bname, MPRIS_PATH, MPRIS_PROPS_IF, "Get", &serr, &sreply, "ss",
                               MPRIS_PLAYER_IF, "PlaybackStatus");
        sd_bus_error_free(&serr);
        if (r < 0)
            continue;

        const char *status = NULL;
        char status_copy[32] = {0};
        sd_bus_message_read(sreply, "v", "s", &status);
        if (status)
            snprintf(status_copy, sizeof(status_copy), "%s", status);

        int active = status_copy[0] &&
                     (strcmp(status_copy, "Playing") == 0 || strcmp(status_copy, "Paused") == 0);
        sd_bus_message_unref(sreply);

        if (!active)
            continue;

        MprisPlayer *e = &out[count++];
        memset(e, 0, sizeof(*e));
        snprintf(e->busname, sizeof(e->busname), "%s", bname);
        mpris_short_name(bname, e->shortname, sizeof(e->shortname));
        snprintf(e->status, sizeof(e->status), "%s", status_copy);
    }
    sd_bus_message_exit_container(reply);
    sd_bus_message_unref(reply);
    return count;
}

/* Read player state */

int mpris_fetch_player_state(sd_bus *bus, MprisPlayer *p) {
    sd_bus_message *reply = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    int r;

    /* clear fields the fetch may not fill, so old values do not survive */
    p->title[0] = '\0';
    p->artist[0] = '\0';
    p->trackid[0] = '\0';
    snprintf(p->status, sizeof(p->status), "%s", "Stopped");

    r = sd_bus_call_method(bus, p->busname, MPRIS_PATH, MPRIS_PROPS_IF, "GetAll", &err, &reply, "s",
                           MPRIS_PLAYER_IF);
    sd_bus_error_free(&err);
    if (r < 0)
        return -1;

    r = sd_bus_message_enter_container(reply, 'a', "{sv}");
    if (r < 0)
        goto out;

    while (sd_bus_message_enter_container(reply, 'e', "sv") > 0) {
        const char *key;
        sd_bus_message_read_basic(reply, 's', &key);

        if (strcmp(key, "PlaybackStatus") == 0) {
            const char *s = NULL;
            sd_bus_message_read(reply, "v", "s", &s);
            if (s)
                snprintf(p->status, sizeof(p->status), "%s", s);
        } else if (strcmp(key, "Volume") == 0) {
            sd_bus_message_read(reply, "v", "d", &p->volume);
        } else {
            sd_bus_message_skip(reply, "v");
        }
        sd_bus_message_exit_container(reply);
    }
    sd_bus_message_exit_container(reply);
out:
    sd_bus_message_unref(reply);

    /* Get Metadata separately */
    reply = NULL;
    r = sd_bus_call_method(bus, p->busname, MPRIS_PATH, MPRIS_PROPS_IF, "Get", &err, &reply, "ss",
                           MPRIS_PLAYER_IF, "Metadata");
    sd_bus_error_free(&err);
    if (r < 0)
        return 0;

    r = sd_bus_message_enter_container(reply, 'v', "a{sv}");
    if (r < 0)
        goto out2;
    r = sd_bus_message_enter_container(reply, 'a', "{sv}");
    if (r < 0) {
        sd_bus_message_exit_container(reply);
        goto out2;
    }

    while (sd_bus_message_enter_container(reply, 'e', "sv") > 0) {
        const char *mkey;
        sd_bus_message_read_basic(reply, 's', &mkey);
        if (strcmp(mkey, "xesam:title") == 0) {
            const char *t = NULL;
            sd_bus_message_read(reply, "v", "s", &t);
            if (t)
                snprintf(p->title, sizeof(p->title), "%s", t);
        } else if (strcmp(mkey, "xesam:artist") == 0) {
            r = sd_bus_message_enter_container(reply, 'v', "as");
            if (r >= 0) {
                r = sd_bus_message_enter_container(reply, 'a', "s");
                if (r >= 0) {
                    const char *a = NULL;
                    if (sd_bus_message_read_basic(reply, 's', &a) > 0 && a)
                        snprintf(p->artist, sizeof(p->artist), "%s", a);
                    while (sd_bus_message_read_basic(reply, 's', &a) > 0) {
                    }
                    sd_bus_message_exit_container(reply);
                }
                sd_bus_message_exit_container(reply);
            }
        } else if (strcmp(mkey, "mpris:trackid") == 0) {
            /* the spec says object path, but some players send a string */
            const char *contents = NULL;
            char type = 0;
            const char *trackid = NULL;
            if (sd_bus_message_peek_type(reply, &type, &contents) >= 0 && type == 'v') {
                if (contents && strcmp(contents, "o") == 0)
                    sd_bus_message_read(reply, "v", "o", &trackid);
                else if (contents && strcmp(contents, "s") == 0)
                    sd_bus_message_read(reply, "v", "s", &trackid);
                else
                    sd_bus_message_skip(reply, "v");
            }
            if (trackid)
                snprintf(p->trackid, sizeof(p->trackid), "%s", trackid);
        } else {
            sd_bus_message_skip(reply, "v");
        }
        sd_bus_message_exit_container(reply);
    }
    sd_bus_message_exit_container(reply);
    sd_bus_message_exit_container(reply);
out2:
    sd_bus_message_unref(reply);
    return 0;
}

int mpris_resolve_unique(sd_bus *bus, MprisPlayer *p) {
    sd_bus_message *reply = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    int r = sd_bus_call_method(bus, DBUS_NAME, DBUS_PATH, DBUS_NAME, "GetNameOwner", &err, &reply,
                               "s", p->busname);
    sd_bus_error_free(&err);
    if (r < 0)
        return -1;

    const char *owner = NULL;
    sd_bus_message_read(reply, "s", &owner);
    if (owner)
        snprintf(p->unique_name, sizeof(p->unique_name), "%s", owner);
    sd_bus_message_unref(reply);
    return 0;
}

int mpris_resolve_pid(sd_bus *bus, MprisPlayer *p) {
    sd_bus_creds *creds = NULL;
    pid_t pid = 0;
    int r = sd_bus_get_name_creds(bus, p->busname, SD_BUS_CREDS_PID, &creds);
    if (r < 0)
        return -1;

    r = sd_bus_creds_get_pid(creds, &pid);
    sd_bus_creds_unref(creds);
    if (r >= 0)
        p->pid = pid;
    return r < 0 ? -1 : 0;
}

/* Emit helper */

static void emit_state(sd_bus *bus, const char *busname, const char *shortname) {
    MprisPlayer player = {0};
    snprintf(player.busname, sizeof(player.busname), "%s", busname);

    if (mpris_fetch_player_state(bus, &player) < 0) {
        emit_player(STDOUT_FILENO, shortname, "", "", "Stopped", 0.0);
        return;
    }
    emit_player(STDOUT_FILENO, shortname, player.title, player.artist, player.status,
                player.volume);
}

/* Commands */

typedef enum {
    MPRIS_CMD_STATUS,
    MPRIS_CMD_PLAY_PAUSE,
    MPRIS_CMD_PLAY,
    MPRIS_CMD_PAUSE,
    MPRIS_CMD_STOP,
    MPRIS_CMD_TRACK_NEXT,
    MPRIS_CMD_TRACK_PREV,
    MPRIS_CMD_POSITION,
    MPRIS_CMD_SEEK,
    MPRIS_CMD_SEEK_ABS,
    MPRIS_CMD_VOL_UP,
    MPRIS_CMD_VOL_DOWN,
    MPRIS_CMD_VOLUME,
    MPRIS_CMD_LOOP,
    MPRIS_CMD_SHUFFLE,
    MPRIS_CMD_OPEN,
    MPRIS_CMD_CYCLE_NEXT,
    MPRIS_CMD_CYCLE_PREV,
} MprisCmd;

static const char *short_name(const char *busname) {
    static char buf[64];
    mpris_short_name(busname, buf, sizeof(buf));
    return buf;
}

static void player_call(sd_bus *bus, const char *busname, const char *method) {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_call_method(bus, busname, MPRIS_PATH, MPRIS_PLAYER_IF, method, &err, NULL, NULL);
    sd_bus_error_free(&err);
}

static sd_bus_message *get_prop_message(sd_bus *bus, const char *busname, const char *prop) {
    sd_bus_message *reply = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    int r = sd_bus_call_method(bus, busname, MPRIS_PATH, MPRIS_PROPS_IF, "Get", &err, &reply, "ss",
                               MPRIS_PLAYER_IF, prop);
    sd_bus_error_free(&err);
    return r < 0 ? NULL : reply;
}

static int get_string_prop(sd_bus *bus, const char *busname, const char *prop, char *buf,
                           size_t len) {
    sd_bus_message *reply = get_prop_message(bus, busname, prop);
    if (!reply)
        return -1;

    const char *s = NULL;
    sd_bus_message_read(reply, "v", "s", &s);
    if (s)
        s_copy(buf, len, s);
    sd_bus_message_unref(reply);
    return s ? 0 : -1;
}

static int get_bool_prop(sd_bus *bus, const char *busname, const char *prop, bool *out) {
    sd_bus_message *reply = get_prop_message(bus, busname, prop);
    if (!reply)
        return -1;

    int v = 0;
    sd_bus_message_read(reply, "v", "b", &v);
    sd_bus_message_unref(reply);
    *out = v != 0;
    return 0;
}

static int get_double_prop(sd_bus *bus, const char *busname, const char *prop, double *out) {
    sd_bus_message *reply = get_prop_message(bus, busname, prop);
    if (!reply)
        return -1;

    sd_bus_message_read(reply, "v", "d", out);
    sd_bus_message_unref(reply);
    return 0;
}

/* Players apply property writes asynchronously; give them a moment. */
static void settle_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000};
    nanosleep(&ts, NULL);
}

static int mpris_oneshot_run(const char *name, MprisCmd cmd, const char *arg) {
    sd_bus *bus = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    char busname[128] = {0};
    int r;

    r = sd_bus_open_user(&bus);
    if (r < 0) {
        fprintf(stderr, "nyq: sd_bus_open_user failed: %s\n", strerror(-r));
        return -1;
    }

    /* cycle commands use their own logic */
    if (cmd == MPRIS_CMD_CYCLE_NEXT || cmd == MPRIS_CMD_CYCLE_PREV) {
        MprisPlayer players[MPRIS_MAX_PLAYERS];
        int n = mpris_list_active_players(bus, NULL, players, MPRIS_MAX_PLAYERS);

        if (n == 0) {
            emit_player(STDOUT_FILENO, "player", "", "", "Stopped", 0.0);
            sd_bus_unref(bus);
            return 0;
        }

        /* find current in state file */
        char cur[64] = {0};
        mpris_state_read(cur, sizeof(cur));

        int cur_idx = -1;
        for (int i = 0; i < n; i++) {
            if (strcmp(players[i].shortname, cur) == 0) {
                cur_idx = i;
                break;
            }
        }

        int dir = (cmd == MPRIS_CMD_CYCLE_NEXT) ? +1 : -1;
        int next_idx;
        if (cur_idx < 0)
            next_idx = dir > 0 ? 0 : n - 1;
        else
            next_idx = (cur_idx + dir + n) % n;

        mpris_state_write(players[next_idx].shortname);
        emit_state(bus, players[next_idx].busname, players[next_idx].shortname);
        {
            sd_bus_message *m = NULL;
            r = sd_bus_message_new_signal(bus, &m, "/org/nyq/player", "org.nyq", "PlayerSwitched");
            if (r >= 0) {
                sd_bus_message_append(m, "s", players[next_idx].shortname);
                sd_bus_send(bus, m, NULL);
                sd_bus_message_unref(m);
            }
        }
        sd_bus_unref(bus);
        return 0;
    }

    /* status: list all active players with focused flag */
    if (cmd == MPRIS_CMD_STATUS) {
        MprisPlayer players[MPRIS_MAX_PLAYERS];
        int n = mpris_list_active_players(bus, name, players, MPRIS_MAX_PLAYERS);

        char focused[64] = {0};
        mpris_state_read(focused, sizeof(focused));

        cJSON *arr = cJSON_CreateArray();
        for (int i = 0; i < n; i++) {
            mpris_fetch_player_state(bus, &players[i]);

            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "name", players[i].shortname);
            cJSON_AddStringToObject(item, "title", players[i].title);
            cJSON_AddStringToObject(item, "artist", players[i].artist);
            cJSON_AddStringToObject(item, "status", players[i].status);
            cJSON_AddNumberToObject(item, "volume", players[i].volume);
            cJSON_AddBoolToObject(item, "focused", strcmp(players[i].shortname, focused) == 0);
            cJSON_AddItemToArray(arr, item);
        }

        emit_player_list(STDOUT_FILENO, arr);
        sd_bus_unref(bus);
        return 0;
    }

    /* all other commands: resolve player first */

    /* for named commands, check state file if no name given */
    char state_name[64] = {0};
    if (!name) {
        mpris_state_read(state_name, sizeof(state_name));
        if (state_name[0])
            name = state_name;
    }

    if (mpris_resolve_player(bus, name, busname, sizeof(busname)) < 0) {
        const char *display = name ? name : "player";
        emit_player(STDOUT_FILENO, display, "", "", "Stopped", 0.0);
        sd_bus_unref(bus);
        return 0;
    }

    const char *pname = short_name(busname);

    if (cmd == MPRIS_CMD_POSITION) {
        sd_bus_message *preply = NULL;
        int64_t pos_us = 0;
        r = sd_bus_call_method(bus, busname, MPRIS_PATH, MPRIS_PROPS_IF, "Get", &err, &preply, "ss",
                               MPRIS_PLAYER_IF, "Position");
        sd_bus_error_free(&err);
        if (r >= 0) {
            sd_bus_message_read(preply, "v", "x", &pos_us);
            sd_bus_message_unref(preply);
            cJSON *root = cJSON_CreateObject();
            cJSON_AddStringToObject(root, "type", "position");
            cJSON_AddStringToObject(root, "name", pname);
            cJSON_AddNumberToObject(root, "position", (double)pos_us / 1000000.0);
            emit_json(STDOUT_FILENO, root);
            cJSON_Delete(root);
        }
        sd_bus_unref(bus);
        return 0;
    }

    if (cmd == MPRIS_CMD_LOOP || cmd == MPRIS_CMD_SHUFFLE) {
        bool is_loop = cmd == MPRIS_CMD_LOOP;
        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "type", is_loop ? "loop" : "shuffle");
        cJSON_AddStringToObject(root, "name", pname);

        if (is_loop) {
            static const char *const modes[] = {"None", "Track", "Playlist"};
            char value[32] = {0};
            get_string_prop(bus, busname, "LoopStatus", value, sizeof(value));
            const char *set = NULL;
            for (size_t j = 0; arg && j < 3; j++)
                if (strcasecmp(arg, modes[j]) == 0)
                    set = modes[j];
            if (set) {
                sd_bus_error serr = SD_BUS_ERROR_NULL;
                int sr = sd_bus_set_property(bus, busname, MPRIS_PATH, MPRIS_PLAYER_IF,
                                             "LoopStatus", &serr, "s", set);
                if (sr < 0)
                    fprintf(stderr, "nyq: cannot set LoopStatus: %s\n",
                            serr.message ? serr.message : strerror(-sr));
                sd_bus_error_free(&serr);
                for (int j = 0; sr >= 0 && j < 20 && strcmp(value, set) != 0; j++) {
                    settle_ms(50);
                    get_string_prop(bus, busname, "LoopStatus", value, sizeof(value));
                }
            }
            cJSON_AddStringToObject(root, "loop", value);
        } else {
            bool value = false;
            get_bool_prop(bus, busname, "Shuffle", &value);
            if (arg && (strcasecmp(arg, "on") == 0 || strcasecmp(arg, "off") == 0)) {
                bool on = strcasecmp(arg, "on") == 0;
                sd_bus_error serr = SD_BUS_ERROR_NULL;
                int sr = sd_bus_set_property(bus, busname, MPRIS_PATH, MPRIS_PLAYER_IF, "Shuffle",
                                             &serr, "b", on);
                if (sr < 0)
                    fprintf(stderr, "nyq: cannot set Shuffle: %s\n",
                            serr.message ? serr.message : strerror(-sr));
                sd_bus_error_free(&serr);
                for (int j = 0; sr >= 0 && j < 20 && value != on; j++) {
                    settle_ms(50);
                    get_bool_prop(bus, busname, "Shuffle", &value);
                }
            }
            cJSON_AddBoolToObject(root, "shuffle", value);
        }

        emit_json(STDOUT_FILENO, root);
        cJSON_Delete(root);
        sd_bus_unref(bus);
        return 0;
    }

    switch (cmd) {
    case MPRIS_CMD_PLAY_PAUSE:
        player_call(bus, busname, "PlayPause");
        break;
    case MPRIS_CMD_PLAY:
        player_call(bus, busname, "Play");
        break;
    case MPRIS_CMD_PAUSE:
        player_call(bus, busname, "Pause");
        break;
    case MPRIS_CMD_STOP:
        player_call(bus, busname, "Stop");
        break;
    case MPRIS_CMD_TRACK_NEXT:
        player_call(bus, busname, "Next");
        break;
    case MPRIS_CMD_TRACK_PREV:
        player_call(bus, busname, "Previous");
        break;
    case MPRIS_CMD_OPEN:
        if (arg) {
            sd_bus_call_method(bus, busname, MPRIS_PATH, MPRIS_PLAYER_IF, "OpenUri", &err, NULL,
                               "s", arg);
            sd_bus_error_free(&err);
        }
        break;
    case MPRIS_CMD_SEEK:
        if (arg) {
            sd_bus_call_method(bus, busname, MPRIS_PATH, MPRIS_PLAYER_IF, "Seek", &err, NULL, "x",
                               (int64_t)(strtod(arg, NULL) * 1000000.0));
            sd_bus_error_free(&err);
        }
        break;
    case MPRIS_CMD_SEEK_ABS: {
        MprisPlayer target = {0};
        snprintf(target.busname, sizeof(target.busname), "%s", busname);
        if (arg && mpris_fetch_player_state(bus, &target) == 0 && target.trackid[0]) {
            sd_bus_call_method(bus, busname, MPRIS_PATH, MPRIS_PLAYER_IF, "SetPosition", &err, NULL,
                               "ox", target.trackid, (int64_t)(strtod(arg, NULL) * 1000000.0));
            sd_bus_error_free(&err);
        }
        break;
    }
    case MPRIS_CMD_VOL_UP:
    case MPRIS_CMD_VOL_DOWN:
    case MPRIS_CMD_VOLUME: {
        const char *level = arg ? arg
                                : (cmd == MPRIS_CMD_VOL_UP     ? "+0.05"
                                   : cmd == MPRIS_CMD_VOL_DOWN ? "-0.05"
                                                               : NULL);
        double vol = 0.0;
        if (get_double_prop(bus, busname, "Volume", &vol) == 0 && level) {
            bool relative = level[0] == '+' || level[0] == '-';
            double target = relative ? vol + strtod(level, NULL) : strtod(level, NULL);
            if (target > 1.0)
                target = 1.0;
            if (target < 0.0)
                target = 0.0;
            sd_bus_error serr = SD_BUS_ERROR_NULL;
            int sr = sd_bus_set_property(bus, busname, MPRIS_PATH, MPRIS_PLAYER_IF, "Volume", &serr,
                                         "d", target);
            if (sr < 0)
                fprintf(stderr, "nyq: cannot set Volume: %s\n",
                        serr.message ? serr.message : strerror(-sr));
            sd_bus_error_free(&serr);
            for (int j = 0;
                 sr >= 0 && j < 20 && (vol > target ? vol - target : target - vol) > 0.001; j++) {
                settle_ms(50);
                get_double_prop(bus, busname, "Volume", &vol);
            }
        }
        break;
    }
    case MPRIS_CMD_STATUS:
        break;
    default:
        break;
    }

    /* update state file with resolved player */
    mpris_state_write(pname);
    emit_state(bus, busname, pname);

    sd_bus_unref(bus);
    return 0;
}

/* Public API */

int mpris_oneshot_status(const char *name) {
    return mpris_oneshot_run(name, MPRIS_CMD_STATUS, NULL);
}
int mpris_oneshot_play_pause(const char *name) {
    return mpris_oneshot_run(name, MPRIS_CMD_PLAY_PAUSE, NULL);
}
int mpris_oneshot_play(const char *name) {
    return mpris_oneshot_run(name, MPRIS_CMD_PLAY, NULL);
}
int mpris_oneshot_pause(const char *name) {
    return mpris_oneshot_run(name, MPRIS_CMD_PAUSE, NULL);
}
int mpris_oneshot_stop(const char *name) {
    return mpris_oneshot_run(name, MPRIS_CMD_STOP, NULL);
}
int mpris_oneshot_track_next(const char *name) {
    return mpris_oneshot_run(name, MPRIS_CMD_TRACK_NEXT, NULL);
}
int mpris_oneshot_track_prev(const char *name) {
    return mpris_oneshot_run(name, MPRIS_CMD_TRACK_PREV, NULL);
}
int mpris_oneshot_position(const char *name) {
    return mpris_oneshot_run(name, MPRIS_CMD_POSITION, NULL);
}
int mpris_oneshot_seek(const char *offset, const char *name) {
    return mpris_oneshot_run(name, MPRIS_CMD_SEEK, offset);
}
int mpris_oneshot_seek_abs(const char *position, const char *name) {
    return mpris_oneshot_run(name, MPRIS_CMD_SEEK_ABS, position);
}
int mpris_oneshot_vol_up(const char *name) {
    return mpris_oneshot_run(name, MPRIS_CMD_VOL_UP, NULL);
}
int mpris_oneshot_vol_down(const char *name) {
    return mpris_oneshot_run(name, MPRIS_CMD_VOL_DOWN, NULL);
}
int mpris_oneshot_volume(const char *level, const char *name) {
    if (level) {
        char *end = NULL;
        strtod(level, &end);
        if (!end || *end != '\0') {
            /* not a number: the argument was a player name */
            if (!name)
                name = level;
            level = NULL;
        }
    }
    return mpris_oneshot_run(name, MPRIS_CMD_VOLUME, level);
}
int mpris_oneshot_loop(const char *mode, const char *name) {
    if (mode && strcasecmp(mode, "None") != 0 && strcasecmp(mode, "Track") != 0 &&
        strcasecmp(mode, "Playlist") != 0) {
        if (!name)
            name = mode;
        mode = NULL;
    }
    return mpris_oneshot_run(name, MPRIS_CMD_LOOP, mode);
}
int mpris_oneshot_shuffle(const char *mode, const char *name) {
    if (mode && strcasecmp(mode, "on") != 0 && strcasecmp(mode, "off") != 0) {
        if (!name)
            name = mode;
        mode = NULL;
    }
    return mpris_oneshot_run(name, MPRIS_CMD_SHUFFLE, mode);
}
int mpris_oneshot_open(const char *uri, const char *name) {
    return mpris_oneshot_run(name, MPRIS_CMD_OPEN, uri);
}
int mpris_oneshot_cycle_next(void) {
    return mpris_oneshot_run(NULL, MPRIS_CMD_CYCLE_NEXT, NULL);
}
int mpris_oneshot_cycle_prev(void) {
    return mpris_oneshot_run(NULL, MPRIS_CMD_CYCLE_PREV, NULL);
}
