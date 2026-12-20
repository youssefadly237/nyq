#include "mpris.h"
#include "util.h"
#include "format.h"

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

/* Resolve player name -> full bus name */

int mpris_resolve_player(sd_bus *bus, const char *name, char *buf, size_t len) {
    char names[MPRIS_MAX_TARGETS][128];
    int n = list_names(bus, names, MPRIS_MAX_TARGETS);

    int best = 0;
    for (int i = 0; i < n; i++) {
        int rank = mpris_match_rank(names[i] + strlen(MPRIS_PREFIX), name);
        if (rank > best) {
            best = rank;
            s_copy(buf, len, names[i]);
            if (rank == 3)
                break;
        }
    }
    return best > 0 ? 0 : -1;
}

/* List active players (Playing or Paused) */

int mpris_list_active_players(sd_bus *bus, const char *filter, MprisPlayer *out, int max) {
    char names[MPRIS_MAX_TARGETS][128];
    int n_names = list_names(bus, names, MPRIS_MAX_TARGETS);
    int count = 0;

    for (int i = 0; i < n_names && count < max; i++) {
        if (filter && mpris_match_rank(names[i] + strlen(MPRIS_PREFIX), filter) == 0)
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

/* Read player state */

static void read_bool(sd_bus_message *m, bool *out) {
    int v = 0;
    sd_bus_message_read(m, "v", "b", &v);
    *out = v != 0;
}

/* Convert the variant at the current position to JSON, consuming it. */
static cJSON *variant_to_json(sd_bus_message *m) {
    char type = 0;
    const char *contents = NULL;
    if (sd_bus_message_peek_type(m, &type, &contents) < 0 || type != 'v' || !contents)
        return NULL;

    if (strcmp(contents, "s") == 0 || strcmp(contents, "o") == 0) {
        const char *s = NULL;
        sd_bus_message_read(m, "v", contents, &s);
        return cJSON_CreateString(s ? s : "");
    }
    if (strcmp(contents, "b") == 0) {
        int v = 0;
        sd_bus_message_read(m, "v", "b", &v);
        return cJSON_CreateBool(v != 0);
    }
    if (strcmp(contents, "d") == 0) {
        double v = 0;
        sd_bus_message_read(m, "v", "d", &v);
        return cJSON_CreateNumber(v);
    }
    if (strcmp(contents, "x") == 0) {
        int64_t v = 0;
        sd_bus_message_read(m, "v", "x", &v);
        return cJSON_CreateNumber((double)v);
    }
    if (strcmp(contents, "t") == 0) {
        uint64_t v = 0;
        sd_bus_message_read(m, "v", "t", &v);
        return cJSON_CreateNumber((double)v);
    }
    if (strcmp(contents, "u") == 0) {
        uint32_t v = 0;
        sd_bus_message_read(m, "v", "u", &v);
        return cJSON_CreateNumber(v);
    }
    if (strcmp(contents, "i") == 0) {
        int32_t v = 0;
        sd_bus_message_read(m, "v", "i", &v);
        return cJSON_CreateNumber(v);
    }
    if (strcmp(contents, "as") == 0) {
        if (sd_bus_message_enter_container(m, 'v', "as") < 0)
            return NULL;

        cJSON *arr = cJSON_CreateArray();
        if (sd_bus_message_enter_container(m, 'a', "s") >= 0) {
            const char *s = NULL;
            while (sd_bus_message_read_basic(m, 's', &s) > 0) {
                cJSON_AddItemToArray(arr, cJSON_CreateString(s ? s : ""));
                s = NULL;
            }
            sd_bus_message_exit_container(m);
        }
        sd_bus_message_exit_container(m);
        return arr;
    }

    sd_bus_message_skip(m, "v");
    return NULL;
}

/* Metadata property as a JSON object, or NULL when unavailable. */
static cJSON *fetch_metadata_json(sd_bus *bus, const char *busname) {
    sd_bus_message *reply = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    int r = sd_bus_call_method(bus, busname, MPRIS_PATH, MPRIS_PROPS_IF, "Get", &err, &reply, "ss",
                               MPRIS_PLAYER_IF, "Metadata");
    sd_bus_error_free(&err);
    if (r < 0)
        return NULL;

    cJSON *meta = NULL;
    if (sd_bus_message_enter_container(reply, 'v', "a{sv}") < 0)
        goto out;
    if (sd_bus_message_enter_container(reply, 'a', "{sv}") < 0) {
        sd_bus_message_exit_container(reply);
        goto out;
    }

    meta = cJSON_CreateObject();
    while (sd_bus_message_enter_container(reply, 'e', "sv") > 0) {
        const char *key = NULL;
        sd_bus_message_read_basic(reply, 's', &key);

        cJSON *value = variant_to_json(reply);
        if (key && value)
            cJSON_AddItemToObject(meta, key, value);
        else if (value)
            cJSON_Delete(value);
        sd_bus_message_exit_container(reply);
    }
    sd_bus_message_exit_container(reply);
    sd_bus_message_exit_container(reply);
out:
    sd_bus_message_unref(reply);
    return meta;
}

int mpris_fetch_player_state(sd_bus *bus, MprisPlayer *p) {
    sd_bus_message *reply = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    int r;

    /* clear fields the fetch may not fill, so old values do not survive */
    p->title[0] = '\0';
    p->artist[0] = '\0';
    p->trackid[0] = '\0';
    p->art_url[0] = '\0';
    p->length_us = 0;
    p->loop_status[0] = '\0';
    p->rate = 1.0;
    p->shuffle = false;
    p->can_control = false;
    p->can_play = false;
    p->can_pause = false;
    p->can_go_next = false;
    p->can_go_prev = false;
    p->can_seek = false;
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
        const char *key = NULL;
        if (sd_bus_message_read_basic(reply, 's', &key) <= 0 || !key) {
            sd_bus_message_skip(reply, "v");
            sd_bus_message_exit_container(reply);
            continue;
        }

        if (strcmp(key, "PlaybackStatus") == 0) {
            const char *s = NULL;
            sd_bus_message_read(reply, "v", "s", &s);
            if (s)
                snprintf(p->status, sizeof(p->status), "%s", s);
        } else if (strcmp(key, "Volume") == 0) {
            sd_bus_message_read(reply, "v", "d", &p->volume);
        } else if (strcmp(key, "Rate") == 0) {
            sd_bus_message_read(reply, "v", "d", &p->rate);
        } else if (strcmp(key, "LoopStatus") == 0) {
            const char *s = NULL;
            sd_bus_message_read(reply, "v", "s", &s);
            if (s)
                s_copy(p->loop_status, sizeof(p->loop_status), s);
        } else if (strcmp(key, "Shuffle") == 0) {
            read_bool(reply, &p->shuffle);
        } else if (strcmp(key, "CanControl") == 0) {
            read_bool(reply, &p->can_control);
        } else if (strcmp(key, "CanPlay") == 0) {
            read_bool(reply, &p->can_play);
        } else if (strcmp(key, "CanPause") == 0) {
            read_bool(reply, &p->can_pause);
        } else if (strcmp(key, "CanGoNext") == 0) {
            read_bool(reply, &p->can_go_next);
        } else if (strcmp(key, "CanGoPrevious") == 0) {
            read_bool(reply, &p->can_go_prev);
        } else if (strcmp(key, "CanSeek") == 0) {
            read_bool(reply, &p->can_seek);
        } else {
            sd_bus_message_skip(reply, "v");
        }
        sd_bus_message_exit_container(reply);
    }
    sd_bus_message_exit_container(reply);
out:
    sd_bus_message_unref(reply);

    cJSON *meta = fetch_metadata_json(bus, p->busname);
    if (!meta)
        return 0;

    cJSON *item = cJSON_GetObjectItemCaseSensitive(meta, "xesam:title");
    if (cJSON_IsString(item) && item->valuestring)
        s_copy(p->title, sizeof(p->title), item->valuestring);

    item = cJSON_GetObjectItemCaseSensitive(meta, "xesam:artist");
    if (cJSON_IsArray(item) && cJSON_GetArraySize(item) > 0)
        item = cJSON_GetArrayItem(item, 0);
    if (cJSON_IsString(item) && item->valuestring)
        s_copy(p->artist, sizeof(p->artist), item->valuestring);

    item = cJSON_GetObjectItemCaseSensitive(meta, "mpris:trackid");
    if (cJSON_IsString(item) && item->valuestring)
        s_copy(p->trackid, sizeof(p->trackid), item->valuestring);

    item = cJSON_GetObjectItemCaseSensitive(meta, "mpris:artUrl");
    if (cJSON_IsString(item) && item->valuestring)
        s_copy(p->art_url, sizeof(p->art_url), item->valuestring);

    item = cJSON_GetObjectItemCaseSensitive(meta, "mpris:length");
    if (cJSON_IsNumber(item))
        p->length_us = (int64_t)item->valuedouble;

    cJSON_Delete(meta);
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

void mpris_player_add_json(cJSON *root, const MprisPlayer *p) {
    cJSON_AddStringToObject(root, "name", p->shortname);
    cJSON_AddStringToObject(root, "title", p->title);
    cJSON_AddStringToObject(root, "artist", p->artist);
    cJSON_AddStringToObject(root, "status", p->status[0] ? p->status : "Stopped");
    cJSON_AddNumberToObject(root, "volume", p->volume);
    if (p->art_url[0])
        cJSON_AddStringToObject(root, "artUrl", p->art_url);
    if (p->length_us > 0)
        cJSON_AddNumberToObject(root, "length", (double)p->length_us / 1000000.0);
    if (p->position > 0)
        cJSON_AddNumberToObject(root, "position", p->position);
    if (p->has_stream_muted)
        cJSON_AddBoolToObject(root, "muted", p->stream_muted);
    cJSON_AddStringToObject(root, "loop", p->loop_status);
    cJSON_AddBoolToObject(root, "shuffle", p->shuffle);
    if (p->rate > 0)
        cJSON_AddNumberToObject(root, "rate", p->rate);
    cJSON_AddBoolToObject(root, "can-control", p->can_control);
    cJSON_AddBoolToObject(root, "can-play", p->can_play);
    cJSON_AddBoolToObject(root, "can-pause", p->can_pause);
    cJSON_AddBoolToObject(root, "can-next", p->can_go_next);
    cJSON_AddBoolToObject(root, "can-prev", p->can_go_prev);
    cJSON_AddBoolToObject(root, "can-seek", p->can_seek);
}

static void emit_stopped(void) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "player");
    cJSON_AddStringToObject(root, "name", "player");
    cJSON_AddStringToObject(root, "status", "Stopped");
    mpris_emit(root);
}

static void emit_state(sd_bus *bus, const char *busname, const char *shortname) {
    MprisPlayer player = {0};
    s_copy(player.busname, sizeof(player.busname), busname);

    if (mpris_fetch_player_state(bus, &player) < 0) {
        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "type", "player");
        cJSON_AddStringToObject(root, "name", shortname);
        cJSON_AddStringToObject(root, "status", "Stopped");
        mpris_emit(root);
        return;
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "player");
    mpris_player_add_json(root, &player);
    mpris_emit(root);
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

/* Selection */

static bool name_in_list(const char *name, const char *list, bool allow_any) {
    if (!list || !list[0])
        return false;

    char copy[512];
    s_copy(copy, sizeof(copy), list);

    char *save = NULL;
    for (char *tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        if (allow_any && strcmp(tok, "%any") == 0)
            return true;
        if (mpris_match_rank(name, tok) > 0)
            return true;
    }
    return false;
}

static bool selection_ignored(const MprisSelection *sel, const char *busname) {
    return sel->ignore && name_in_list(busname + strlen(MPRIS_PREFIX), sel->ignore, false);
}

static bool selection_matches(const MprisSelection *sel, const char *busname) {
    if (selection_ignored(sel, busname))
        return false;
    if (sel->player && sel->player[0])
        return name_in_list(busname + strlen(MPRIS_PREFIX), sel->player, true);
    return true;
}

static void target_add(char out[][128], int *n, int max, const char *busname) {
    for (int i = 0; i < *n; i++)
        if (strcmp(out[i], busname) == 0)
            return;
    if (*n >= max)
        return;
    s_copy(out[*n], 128, busname);
    (*n)++;
}

static int select_targets(sd_bus *bus, const MprisSelection *sel, char out[][128], int max) {
    char names[MPRIS_MAX_TARGETS][128];
    int n_names = list_names(bus, names, MPRIS_MAX_TARGETS);
    int n = 0;

    if (sel->player && sel->player[0]) {
        char list[512];
        s_copy(list, sizeof(list), sel->player);
        char *save = NULL;
        for (char *tok = strtok_r(list, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            for (int i = 0; i < n_names; i++) {
                const char *suffix = names[i] + strlen(MPRIS_PREFIX);
                if ((strcmp(tok, "%any") == 0 || mpris_match_rank(suffix, tok) > 0) &&
                    !selection_ignored(sel, names[i]))
                    target_add(out, &n, max, names[i]);
            }
        }
    } else {
        char focused[64] = {0};
        mpris_state_read(focused, sizeof(focused));
        for (int i = 0; i < n_names; i++) {
            char pname[64];
            mpris_short_name(names[i], pname, sizeof(pname));
            if (focused[0] && strcmp(pname, focused) == 0 && selection_matches(sel, names[i]))
                target_add(out, &n, max, names[i]);
        }
        for (int i = 0; i < n_names; i++)
            if (selection_matches(sel, names[i]))
                target_add(out, &n, max, names[i]);
    }

    if (!sel->all && n > 1)
        n = 1;
    return n;
}

/* Property helpers */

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

/* Look up a metadata key, accepting the bare name ("album") as well as
 * the full form ("xesam:album"). */
static cJSON *metadata_item(cJSON *meta, const char *key) {
    cJSON *item = cJSON_GetObjectItemCaseSensitive(meta, key);
    if (item)
        return item;

    char full[128];
    snprintf(full, sizeof(full), "xesam:%s", key);
    item = cJSON_GetObjectItemCaseSensitive(meta, full);
    if (item)
        return item;

    snprintf(full, sizeof(full), "mpris:%s", key);
    return cJSON_GetObjectItemCaseSensitive(meta, full);
}

static void run_action(sd_bus *bus, const char *busname, MprisCmd cmd, const char *arg) {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    char pname[64];
    mpris_short_name(busname, pname, sizeof(pname));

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
        s_copy(target.busname, sizeof(target.busname), busname);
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
    case MPRIS_CMD_LOOP: {
        static const char *const modes[] = {"None", "Track", "Playlist"};
        char value[32] = {0};
        get_string_prop(bus, busname, "LoopStatus", value, sizeof(value));

        const char *set = NULL;
        for (size_t j = 0; arg && j < 3; j++)
            if (strcasecmp(arg, modes[j]) == 0)
                set = modes[j];

        if (set) {
            sd_bus_error serr = SD_BUS_ERROR_NULL;
            int sr = sd_bus_set_property(bus, busname, MPRIS_PATH, MPRIS_PLAYER_IF, "LoopStatus",
                                         &serr, "s", set);
            if (sr < 0)
                fprintf(stderr, "nyq: cannot set LoopStatus: %s\n",
                        serr.message ? serr.message : strerror(-sr));
            sd_bus_error_free(&serr);
            for (int j = 0; sr >= 0 && j < 20 && strcmp(value, set) != 0; j++) {
                settle_ms(50);
                get_string_prop(bus, busname, "LoopStatus", value, sizeof(value));
            }
        }

        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "type", "loop");
        cJSON_AddStringToObject(root, "name", pname);
        cJSON_AddStringToObject(root, "loop", value);
        mpris_emit(root);
        return;
    }
    case MPRIS_CMD_SHUFFLE: {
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

        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "type", "shuffle");
        cJSON_AddStringToObject(root, "name", pname);
        cJSON_AddBoolToObject(root, "shuffle", value);
        mpris_emit(root);
        return;
    }
    default:
        break;
    }

    emit_state(bus, busname, pname);
}

static int mpris_oneshot_run(const MprisSelection *sel, MprisCmd cmd, const char *arg) {
    sd_bus *bus = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    MprisSelection empty = {0};
    int r;

    if (!sel)
        sel = &empty;

    r = sd_bus_open_user(&bus);
    if (r < 0) {
        fprintf(stderr, "nyq: sd_bus_open_user failed: %s\n", strerror(-r));
        return -1;
    }

    if (cmd == MPRIS_CMD_CYCLE_NEXT || cmd == MPRIS_CMD_CYCLE_PREV) {
        MprisPlayer players[MPRIS_MAX_PLAYERS];
        int n = mpris_list_active_players(bus, NULL, players, MPRIS_MAX_PLAYERS);

        if (n == 0) {
            emit_stopped();
            sd_bus_unref(bus);
            return 0;
        }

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

        sd_bus_message *m = NULL;
        r = sd_bus_message_new_signal(bus, &m, "/org/nyq/player", "org.nyq", "PlayerSwitched");
        if (r >= 0) {
            sd_bus_message_append(m, "s", players[next_idx].shortname);
            sd_bus_send(bus, m, NULL);
            sd_bus_message_unref(m);
        }
        sd_bus_unref(bus);
        return 0;
    }

    if (cmd == MPRIS_CMD_STATUS) {
        MprisPlayer players[MPRIS_MAX_PLAYERS];
        int n = mpris_list_active_players(bus, NULL, players, MPRIS_MAX_PLAYERS);

        char focused[64] = {0};
        mpris_state_read(focused, sizeof(focused));

        cJSON *arr = cJSON_CreateArray();
        for (int i = 0; i < n; i++) {
            if (!selection_matches(sel, players[i].busname))
                continue;
            mpris_fetch_player_state(bus, &players[i]);

            cJSON *item = cJSON_CreateObject();
            mpris_player_add_json(item, &players[i]);
            cJSON_AddBoolToObject(item, "focused", strcmp(players[i].shortname, focused) == 0);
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

    char targets[MPRIS_MAX_TARGETS][128];
    int n = select_targets(bus, sel, targets, MPRIS_MAX_TARGETS);

    if (cmd == MPRIS_CMD_POSITION) {
        if (n == 0) {
            emit_stopped();
        } else {
            sd_bus_message *preply = NULL;
            int64_t pos_us = 0;
            r = sd_bus_call_method(bus, targets[0], MPRIS_PATH, MPRIS_PROPS_IF, "Get", &err,
                                   &preply, "ss", MPRIS_PLAYER_IF, "Position");
            sd_bus_error_free(&err);
            if (r >= 0) {
                sd_bus_message_read(preply, "v", "x", &pos_us);
                sd_bus_message_unref(preply);
                cJSON *root = cJSON_CreateObject();
                cJSON_AddStringToObject(root, "type", "position");
                char pname[64];
                mpris_short_name(targets[0], pname, sizeof(pname));
                cJSON_AddStringToObject(root, "name", pname);
                cJSON_AddNumberToObject(root, "position", (double)pos_us / 1000000.0);
                mpris_emit(root);
            }
        }
        sd_bus_unref(bus);
        return 0;
    }

    if (n == 0) {
        emit_stopped();
    } else {
        for (int i = 0; i < n; i++)
            run_action(bus, targets[i], cmd, arg);
        if (n == 1) {
            char pname[64];
            mpris_short_name(targets[0], pname, sizeof(pname));
            mpris_state_write(pname);
        }
    }

    sd_bus_unref(bus);
    return 0;
}

int mpris_oneshot_metadata(const MprisSelection *sel, int nargs, char *const *args) {
    sd_bus *bus = NULL;
    MprisSelection empty = {0};
    int r = sd_bus_open_user(&bus);
    if (r < 0) {
        fprintf(stderr, "nyq: sd_bus_open_user failed: %s\n", strerror(-r));
        return -1;
    }
    if (!sel)
        sel = &empty;

    char targets[MPRIS_MAX_TARGETS][128];
    int n = select_targets(bus, sel, targets, MPRIS_MAX_TARGETS);
    if (n == 0) {
        emit_stopped();
        sd_bus_unref(bus);
        return 0;
    }

    for (int t = 0; t < n; t++) {
        cJSON *meta = fetch_metadata_json(bus, targets[t]);
        if (!meta)
            meta = cJSON_CreateObject();

        char pname[64];
        mpris_short_name(targets[t], pname, sizeof(pname));

        if (nargs > 0) {
            cJSON *filtered = cJSON_CreateObject();
            for (int i = 0; i < nargs; i++) {
                cJSON *item = metadata_item(meta, args[i]);
                if (item)
                    cJSON_AddItemToObject(filtered, args[i], cJSON_Duplicate(item, true));
            }
            cJSON_Delete(meta);
            meta = filtered;
        }

        if (g_format) {
            cJSON *ctx = cJSON_Duplicate(meta, true);
            cJSON_AddStringToObject(ctx, "name", pname);
            cJSON *len = cJSON_GetObjectItemCaseSensitive(meta, "mpris:length");
            if (cJSON_IsNumber(len))
                cJSON_AddNumberToObject(ctx, "length", len->valuedouble / 1000000.0);
            cJSON *mi = NULL;
            cJSON_ArrayForEach(mi, meta) {
                const char *colon = strchr(mi->string, ':');
                if (colon && !cJSON_GetObjectItemCaseSensitive(ctx, colon + 1))
                    cJSON_AddItemToObject(ctx, colon + 1, cJSON_Duplicate(mi, true));
            }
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
    int r = sd_bus_open_user(&bus);
    if (r < 0) {
        fprintf(stderr, "nyq: sd_bus_open_user failed: %s\n", strerror(-r));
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

/* Public API */

int mpris_oneshot_status(const MprisSelection *sel) {
    return mpris_oneshot_run(sel, MPRIS_CMD_STATUS, NULL);
}
int mpris_oneshot_play_pause(const MprisSelection *sel) {
    return mpris_oneshot_run(sel, MPRIS_CMD_PLAY_PAUSE, NULL);
}
int mpris_oneshot_play(const MprisSelection *sel) {
    return mpris_oneshot_run(sel, MPRIS_CMD_PLAY, NULL);
}
int mpris_oneshot_pause(const MprisSelection *sel) {
    return mpris_oneshot_run(sel, MPRIS_CMD_PAUSE, NULL);
}
int mpris_oneshot_stop(const MprisSelection *sel) {
    return mpris_oneshot_run(sel, MPRIS_CMD_STOP, NULL);
}
int mpris_oneshot_track_next(const MprisSelection *sel) {
    return mpris_oneshot_run(sel, MPRIS_CMD_TRACK_NEXT, NULL);
}
int mpris_oneshot_track_prev(const MprisSelection *sel) {
    return mpris_oneshot_run(sel, MPRIS_CMD_TRACK_PREV, NULL);
}
int mpris_oneshot_position(const MprisSelection *sel) {
    return mpris_oneshot_run(sel, MPRIS_CMD_POSITION, NULL);
}
int mpris_oneshot_seek(const MprisSelection *sel, const char *offset) {
    return mpris_oneshot_run(sel, MPRIS_CMD_SEEK, offset);
}
int mpris_oneshot_seek_abs(const MprisSelection *sel, const char *position) {
    return mpris_oneshot_run(sel, MPRIS_CMD_SEEK_ABS, position);
}
int mpris_oneshot_vol_up(const MprisSelection *sel) {
    return mpris_oneshot_run(sel, MPRIS_CMD_VOL_UP, NULL);
}
int mpris_oneshot_vol_down(const MprisSelection *sel) {
    return mpris_oneshot_run(sel, MPRIS_CMD_VOL_DOWN, NULL);
}
int mpris_oneshot_volume(const MprisSelection *sel, const char *level) {
    return mpris_oneshot_run(sel, MPRIS_CMD_VOLUME, level);
}
int mpris_oneshot_loop(const MprisSelection *sel, const char *mode) {
    return mpris_oneshot_run(sel, MPRIS_CMD_LOOP, mode);
}
int mpris_oneshot_shuffle(const MprisSelection *sel, const char *mode) {
    return mpris_oneshot_run(sel, MPRIS_CMD_SHUFFLE, mode);
}
int mpris_oneshot_open(const MprisSelection *sel, const char *uri) {
    return mpris_oneshot_run(sel, MPRIS_CMD_OPEN, uri);
}
int mpris_oneshot_cycle_next(void) {
    return mpris_oneshot_run(NULL, MPRIS_CMD_CYCLE_NEXT, NULL);
}
int mpris_oneshot_cycle_prev(void) {
    return mpris_oneshot_run(NULL, MPRIS_CMD_CYCLE_PREV, NULL);
}
