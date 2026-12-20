#include "mpris.h"
#include "util.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>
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
    MPRIS_CMD_TRACK_NEXT,
    MPRIS_CMD_TRACK_PREV,
    MPRIS_CMD_VOL_UP,
    MPRIS_CMD_VOL_DOWN,
    MPRIS_CMD_CYCLE_NEXT,
    MPRIS_CMD_CYCLE_PREV,
} MprisCmd;

static const char *short_name(const char *busname) {
    static char buf[64];
    mpris_short_name(busname, buf, sizeof(buf));
    return buf;
}

static int mpris_oneshot_run(const char *name, MprisCmd cmd) {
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

    switch (cmd) {
    case MPRIS_CMD_PLAY_PAUSE:
        sd_bus_call_method(bus, busname, MPRIS_PATH, MPRIS_PLAYER_IF, "PlayPause", &err, NULL,
                           NULL);
        sd_bus_error_free(&err);
        break;
    case MPRIS_CMD_TRACK_NEXT:
        sd_bus_call_method(bus, busname, MPRIS_PATH, MPRIS_PLAYER_IF, "Next", &err, NULL, NULL);
        sd_bus_error_free(&err);
        break;
    case MPRIS_CMD_TRACK_PREV:
        sd_bus_call_method(bus, busname, MPRIS_PATH, MPRIS_PLAYER_IF, "Previous", &err, NULL, NULL);
        sd_bus_error_free(&err);
        break;
    case MPRIS_CMD_VOL_UP:
    case MPRIS_CMD_VOL_DOWN: {
        sd_bus_message *vreply = NULL;
        r = sd_bus_call_method(bus, busname, MPRIS_PATH, MPRIS_PROPS_IF, "Get", &err, &vreply, "ss",
                               MPRIS_PLAYER_IF, "Volume");
        sd_bus_error_free(&err);
        if (r >= 0) {
            double vol = 0.0;
            sd_bus_message_read(vreply, "v", "d", &vol);
            sd_bus_message_unref(vreply);
            vol += (cmd == MPRIS_CMD_VOL_UP) ? 0.05 : -0.05;
            if (vol > 1.0)
                vol = 1.0;
            if (vol < 0.0)
                vol = 0.0;
            sd_bus_set_property(bus, busname, MPRIS_PATH, MPRIS_PLAYER_IF, "Volume", &err, "d",
                                vol);
            sd_bus_error_free(&err);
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
    return mpris_oneshot_run(name, MPRIS_CMD_STATUS);
}
int mpris_oneshot_play_pause(const char *name) {
    return mpris_oneshot_run(name, MPRIS_CMD_PLAY_PAUSE);
}
int mpris_oneshot_track_next(const char *name) {
    return mpris_oneshot_run(name, MPRIS_CMD_TRACK_NEXT);
}
int mpris_oneshot_track_prev(const char *name) {
    return mpris_oneshot_run(name, MPRIS_CMD_TRACK_PREV);
}
int mpris_oneshot_vol_up(const char *name) {
    return mpris_oneshot_run(name, MPRIS_CMD_VOL_UP);
}
int mpris_oneshot_vol_down(const char *name) {
    return mpris_oneshot_run(name, MPRIS_CMD_VOL_DOWN);
}
int mpris_oneshot_cycle_next(void) {
    return mpris_oneshot_run(NULL, MPRIS_CMD_CYCLE_NEXT);
}
int mpris_oneshot_cycle_prev(void) {
    return mpris_oneshot_run(NULL, MPRIS_CMD_CYCLE_PREV);
}
