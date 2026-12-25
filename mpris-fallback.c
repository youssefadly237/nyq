#include "mpris.h"
#include "mpris-internal.h"
#include "sock.h"
#include "util.h"
#include "format.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <cJSON.h>
#include <systemd/sd-bus.h>

#define MPRIS_MAX_TARGETS 32

static const char *g_format = NULL;

void mpris_set_format(const char *fmt) {
    g_format = fmt;
}

/* Print root, rendered through the --format template when one is set. */
static void mpris_emit(cJSON *root) {
    if (g_format) {
        char *line = format_render(g_format, root);
        if (line) {
            printf("%s\n", line);
            free(line);
        }
        cJSON_Delete(root);
        return;
    }
    emit_json(STDOUT_FILENO, root);
    cJSON_Delete(root);
}

/* List all MPRIS bus names. */
static int list_names(sd_bus *bus, char names[][128], int max) {
    sd_bus_message *reply = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    int count = 0;

    int r =
        sd_bus_call_method(bus, DBUS_NAME, DBUS_PATH, DBUS_NAME, "ListNames", &err, &reply, NULL);
    sd_bus_error_free(&err);
    if (r < 0)
        return 0;

    if (sd_bus_message_enter_container(reply, 'a', "s") < 0) {
        sd_bus_message_unref(reply);
        return 0;
    }

    const char *bname = NULL;
    while (sd_bus_message_read_basic(reply, 's', &bname) > 0 && count < max) {
        if (strncmp(bname, MPRIS_PREFIX, strlen(MPRIS_PREFIX)) == 0) {
            s_copy(names[count], 128, bname);
            count++;
        }
        bname = NULL;
    }

    sd_bus_message_exit_container(reply);
    sd_bus_message_unref(reply);
    return count;
}

/* List active players (Playing or Paused) */

static int list_active_players(sd_bus *bus, const char *filter, MprisPlayer *out, int max) {
    char names[MPRIS_MAX_TARGETS][128];
    int n_names = list_names(bus, names, MPRIS_MAX_TARGETS);
    int count = 0;

    for (int i = 0; i < n_names && count < max; i++) {
        if (filter && name_match_rank(names[i] + strlen(MPRIS_PREFIX), filter) == 0)
            continue;

        sd_bus_message *sreply = NULL;
        sd_bus_error serr = SD_BUS_ERROR_NULL;
        int r = sd_bus_call_method(bus, names[i], MPRIS_PATH, MPRIS_PROPS_IF, "Get", &serr, &sreply,
                                   "ss", MPRIS_PLAYER_IF, "PlaybackStatus");
        sd_bus_error_free(&serr);
        if (r < 0)
            continue;

        const char *status = NULL;
        char status_copy[32] = {0};
        sd_bus_message_read(sreply, "v", "s", &status);
        if (status)
            s_copy(status_copy, sizeof(status_copy), status);
        sd_bus_message_unref(sreply);

        int active = status_copy[0] &&
                     (strcmp(status_copy, "Playing") == 0 || strcmp(status_copy, "Paused") == 0);
        if (!active)
            continue;

        MprisPlayer *e = &out[count++];
        memset(e, 0, sizeof(*e));
        s_copy(e->busname, sizeof(e->busname), names[i]);
        mpris_short_name(names[i], e->shortname, sizeof(e->shortname));
        s_copy(e->status, sizeof(e->status), status_copy);
    }
    return count;
}

/* One-shot fallbacks, used when the daemon is not running. */

cJSON *mpris_player_stopped(const char *name, bool reply) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "player");
    cJSON_AddStringToObject(root, "name", name);
    cJSON_AddStringToObject(root, "status", "Stopped");
    if (reply)
        cJSON_AddBoolToObject(root, "reply", true);
    return root;
}

static void emit_stopped(void) {
    mpris_emit(mpris_player_stopped("player", false));
}

static int fallback_targets(sd_bus *bus, const MprisSelection *sel, char out[][128], int max) {
    char names[MPRIS_MAX_TARGETS][128];
    int n_names = list_names(bus, names, MPRIS_MAX_TARGETS);
    MprisPlayer players[MPRIS_MAX_TARGETS];

    memset(players, 0, sizeof(players));
    for (int i = 0; i < n_names; i++) {
        s_copy(players[i].busname, sizeof(players[i].busname), names[i]);
        mpris_short_name(names[i], players[i].shortname, sizeof(players[i].shortname));
    }

    char focused[256] = {0};
    const char *focused_name =
        sock_query_focused_app(focused, sizeof(focused)) == 0 ? focused : NULL;
    MprisSelection empty = {0};
    return mpris_resolve_targets(players, n_names, sel ? sel : &empty, focused_name, out, max);
}

static int fallback_action(const MprisSelection *sel, MprisCmd cmd, const char *arg) {
    sd_bus *bus = NULL;
    if (sd_bus_open_user(&bus) < 0) {
        fprintf(stderr, "nyq: cannot connect to the session bus\n");
        return -1;
    }

    char targets[MPRIS_MAX_TARGETS][128];
    int n = fallback_targets(bus, sel, targets, MPRIS_MAX_TARGETS);
    if (n == 0) {
        emit_stopped();
    } else {
        for (int i = 0; i < n; i++) {
            cJSON *root = mpris_apply_action(bus, targets[i], cmd, arg);
            if (root)
                mpris_emit(root);
        }
    }
    sd_bus_unref(bus);
    return 0;
}

int mpris_oneshot_status(const MprisSelection *sel) {
    sd_bus *bus = NULL;
    if (sd_bus_open_user(&bus) < 0) {
        fprintf(stderr, "nyq: cannot connect to the session bus\n");
        return -1;
    }

    MprisPlayer players[MPRIS_MAX_PLAYERS];
    int n = list_active_players(bus, NULL, players, MPRIS_MAX_PLAYERS);
    char focused[256] = {0};
    bool have_focused = sock_query_focused_app(focused, sizeof(focused)) == 0;
    MprisSelection empty = {0};
    if (!sel)
        sel = &empty;

    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < n; i++) {
        if (!mpris_selection_matches(sel, players[i].busname))
            continue;
        mpris_fetch_player_state(bus, &players[i]);
        cJSON *item = cJSON_CreateObject();
        mpris_player_add_json(item, &players[i]);
        cJSON_AddBoolToObject(item, "focused",
                              have_focused && strcasecmp(players[i].shortname, focused) == 0);
        if (g_format) {
            char *line = format_render(g_format, item);
            if (line) {
                printf("%s\n", line);
                free(line);
            }
            cJSON_Delete(item);
        } else {
            cJSON_AddItemToArray(arr, item);
        }
    }

    if (g_format)
        cJSON_Delete(arr);
    else
        emit_player_list(STDOUT_FILENO, arr);
    sd_bus_unref(bus);
    return 0;
}

int mpris_oneshot_position(const MprisSelection *sel) {
    sd_bus *bus = NULL;
    if (sd_bus_open_user(&bus) < 0) {
        fprintf(stderr, "nyq: cannot connect to the session bus\n");
        return -1;
    }

    char targets[MPRIS_MAX_TARGETS][128];
    int n = fallback_targets(bus, sel, targets, MPRIS_MAX_TARGETS);
    if (n == 0) {
        emit_stopped();
    } else {
        sd_bus_message *reply = NULL;
        sd_bus_error err = SD_BUS_ERROR_NULL;
        int64_t pos_us = 0;
        int r = sd_bus_call_method(bus, targets[0], MPRIS_PATH, MPRIS_PROPS_IF, "Get", &err, &reply,
                                   "ss", MPRIS_PLAYER_IF, "Position");
        sd_bus_error_free(&err);
        if (r >= 0) {
            sd_bus_message_read(reply, "v", "x", &pos_us);
            sd_bus_message_unref(reply);
            char pname[64];
            mpris_short_name(targets[0], pname, sizeof(pname));
            cJSON *root = cJSON_CreateObject();
            cJSON_AddStringToObject(root, "type", "position");
            cJSON_AddStringToObject(root, "name", pname);
            cJSON_AddNumberToObject(root, "position", (double)pos_us / 1000000.0);
            mpris_emit(root);
        }
    }
    sd_bus_unref(bus);
    return 0;
}

int mpris_oneshot_metadata(const MprisSelection *sel, int nargs, char *const *args) {
    sd_bus *bus = NULL;
    if (sd_bus_open_user(&bus) < 0) {
        fprintf(stderr, "nyq: cannot connect to the session bus\n");
        return -1;
    }

    char targets[MPRIS_MAX_TARGETS][128];
    int n = fallback_targets(bus, sel, targets, MPRIS_MAX_TARGETS);
    if (n == 0) {
        emit_stopped();
        sd_bus_unref(bus);
        return 0;
    }

    for (int t = 0; t < n; t++) {
        cJSON *meta = mpris_fetch_metadata_json(bus, targets[t]);
        if (!meta)
            meta = cJSON_CreateObject();

        char pname[64];
        mpris_short_name(targets[t], pname, sizeof(pname));

        if (nargs > 0) {
            cJSON *filtered = cJSON_CreateObject();
            for (int i = 0; i < nargs; i++) {
                cJSON *item = mpris_metadata_item(meta, args[i]);
                if (item)
                    cJSON_AddItemToObject(filtered, args[i], cJSON_Duplicate(item, true));
            }
            cJSON_Delete(meta);
            meta = filtered;
        }

        if (g_format) {
            cJSON *ctx = format_metadata_context(meta, pname);
            char *line = format_render(g_format, ctx);
            if (line) {
                printf("%s\n", line);
                free(line);
            }
            cJSON_Delete(ctx);
            cJSON_Delete(meta);
        } else {
            cJSON *root = cJSON_CreateObject();
            cJSON_AddStringToObject(root, "type", "metadata");
            cJSON_AddStringToObject(root, "name", pname);
            cJSON_AddItemToObject(root, "metadata", meta);
            emit_json(STDOUT_FILENO, root);
            cJSON_Delete(root);
        }
    }
    sd_bus_unref(bus);
    return 0;
}

int mpris_list_players(void) {
    sd_bus *bus = NULL;
    if (sd_bus_open_user(&bus) < 0) {
        fprintf(stderr, "nyq: cannot connect to the session bus\n");
        return -1;
    }

    char names[MPRIS_MAX_TARGETS][128];
    int n = list_names(bus, names, MPRIS_MAX_TARGETS);
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < n; i++) {
        char pname[64];
        mpris_short_name(names[i], pname, sizeof(pname));
        if (g_format) {
            cJSON *ctx = cJSON_CreateObject();
            cJSON_AddStringToObject(ctx, "name", pname);
            char *line = format_render(g_format, ctx);
            if (line) {
                printf("%s\n", line);
                free(line);
            }
            cJSON_Delete(ctx);
        } else {
            cJSON_AddItemToArray(arr, cJSON_CreateString(pname));
        }
    }

    if (!g_format) {
        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "type", "player-names");
        cJSON_AddItemToObject(root, "players", arr);
        mpris_emit(root);
    } else {
        cJSON_Delete(arr);
    }
    sd_bus_unref(bus);
    return 0;
}

int mpris_oneshot_play_pause(const MprisSelection *sel) {
    return fallback_action(sel, MPRIS_CMD_PLAY_PAUSE, NULL);
}
int mpris_oneshot_play(const MprisSelection *sel) {
    return fallback_action(sel, MPRIS_CMD_PLAY, NULL);
}
int mpris_oneshot_pause(const MprisSelection *sel) {
    return fallback_action(sel, MPRIS_CMD_PAUSE, NULL);
}
int mpris_oneshot_stop(const MprisSelection *sel) {
    return fallback_action(sel, MPRIS_CMD_STOP, NULL);
}
int mpris_oneshot_track_next(const MprisSelection *sel) {
    return fallback_action(sel, MPRIS_CMD_TRACK_NEXT, NULL);
}
int mpris_oneshot_track_prev(const MprisSelection *sel) {
    return fallback_action(sel, MPRIS_CMD_TRACK_PREV, NULL);
}
int mpris_oneshot_seek(const MprisSelection *sel, const char *offset) {
    return fallback_action(sel, MPRIS_CMD_SEEK, offset);
}
int mpris_oneshot_seek_abs(const MprisSelection *sel, const char *position) {
    return fallback_action(sel, MPRIS_CMD_SEEK_ABS, position);
}
int mpris_oneshot_vol_up(const MprisSelection *sel) {
    return fallback_action(sel, MPRIS_CMD_VOL_UP, NULL);
}
int mpris_oneshot_vol_down(const MprisSelection *sel) {
    return fallback_action(sel, MPRIS_CMD_VOL_DOWN, NULL);
}
int mpris_oneshot_volume(const MprisSelection *sel, const char *level) {
    return fallback_action(sel, MPRIS_CMD_VOLUME, level);
}
int mpris_oneshot_loop(const MprisSelection *sel, const char *mode) {
    return fallback_action(sel, MPRIS_CMD_LOOP, mode);
}
int mpris_oneshot_shuffle(const MprisSelection *sel, const char *mode) {
    return fallback_action(sel, MPRIS_CMD_SHUFFLE, mode);
}
int mpris_oneshot_open(const MprisSelection *sel, const char *uri) {
    return fallback_action(sel, MPRIS_CMD_OPEN, uri);
}
