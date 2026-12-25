#include "daemon-internal.h"
#include "util.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include <systemd/sd-bus.h>

#include <cJSON.h>

BusDaemon *g_bus = NULL;

cJSON *player_to_json(const MprisPlayer *p) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "player");
    mpris_player_add_json(root, p);
    return root;
}

void push_player_event(const MprisPlayer *p, enum EventKind kind) {
    cJSON *root = player_to_json(p);
    cJSON_AddStringToObject(root, "kind", kind_name(kind));
    emit_event_json(root);
}

/* Most significant MPRIS change between two states. */
static enum EventKind player_change_kind(const MprisPlayer *before, const MprisPlayer *after) {
    if (strcmp(before->trackid, after->trackid) != 0 || strcmp(before->title, after->title) != 0)
        return KIND_SONG_CHANGE;
    if (strcmp(before->status, after->status) != 0)
        return KIND_PLAYER_STATUS;
    if (before->volume != after->volume)
        return KIND_PLAYER_VOLUME;
    if (strcmp(before->loop_status, after->loop_status) != 0)
        return KIND_PLAYER_LOOP;
    if (before->shuffle != after->shuffle)
        return KIND_PLAYER_SHUFFLE;
    return KIND_PLAYER;
}

/* Replace MPRIS-owned state from src, keeping stream-owned state in dst.
 * src must be a copy of dst (plus whatever the fetch changed). */
static void player_apply(MprisPlayer *dst, const MprisPlayer *src) {
    bool has_muted = dst->has_stream_muted;
    bool muted = dst->stream_muted;
    bool needs_fetch = dst->needs_fetch;

    *dst = *src;
    dst->has_stream_muted = has_muted;
    dst->stream_muted = muted;
    dst->needs_fetch = needs_fetch;
}

/* Player helpers */

static MprisPlayer *bus_find_by_unique(BusDaemon *b, const char *unique) {
    for (int i = 0; i < b->n_players; i++)
        if (b->players[i].unique_name[0] && strcmp(b->players[i].unique_name, unique) == 0)
            return &b->players[i];
    return NULL;
}

MprisPlayer *bus_find_by_pid(BusDaemon *b, pid_t pid) {
    if (pid <= 0)
        return NULL;
    for (int i = 0; i < b->n_players; i++)
        if (b->players[i].pid == pid)
            return &b->players[i];
    return NULL;
}

MprisPlayer *bus_find_by_busname(BusDaemon *b, const char *busname) {
    for (int i = 0; i < b->n_players; i++)
        if (strcmp(b->players[i].busname, busname) == 0)
            return &b->players[i];
    return NULL;
}

MprisPlayer *bus_find_by_name(BusDaemon *b, const char *name) {
    if (!name || !name[0])
        return NULL;
    for (int i = 0; i < b->n_players; i++) {
        if (name_match_rank(b->players[i].shortname, name) > 0)
            return &b->players[i];
    }
    return NULL;
}

/* Called from a PW callback. Looks up the MPRIS player by pid first,
 * then falls back to name matching, copies whatever metadata we already
 * have, and marks needs_fetch if the title is still empty so the main
 * loop can do a proper D-Bus round-trip. */
void push_stream_player_event(DaemonStream *stream, double volume, bool muted,
                              enum NodeChange change) {
    MprisPlayer event = {0};

    s_copy(event.shortname, sizeof(event.shortname), stream->name[0] ? stream->name : "player");
    s_copy(event.title, sizeof(event.title), stream->title);
    s_copy(event.artist, sizeof(event.artist), stream->artist);
    s_copy(event.status, sizeof(event.status), "Playing");
    event.volume = volume;

    pid_t pid = stream->pid;
    uint32_t client_id = stream->client_id;

    if (g_bus) {
        MprisPlayer *p = NULL;
        DaemonPwClient *client = NULL;

        if (pid > 0)
            p = bus_find_by_pid(g_bus, pid);
        if (!p && client_id > 0 && g_pw) {
            client = pw_find_client(g_pw, client_id);
            if (client && client->pid > 0)
                p = bus_find_by_pid(g_bus, client->pid);
        }
        if (!p && stream->name[0])
            p = bus_find_by_name(g_bus, stream->name);
        if (!p && client && client->app_name[0])
            p = bus_find_by_name(g_bus, client->app_name);
        if (p) {
            event = *p;
            if (stream->title[0])
                s_copy(event.title, sizeof(event.title), stream->title);
            if (stream->artist[0])
                s_copy(event.artist, sizeof(event.artist), stream->artist);
            event.has_stream_muted = true;
            event.stream_muted = muted;
            if (!event.title[0])
                event.needs_fetch = true;
        }
    }

    push_player_event(&event, change == NODE_CHANGE_MUTE ? KIND_PLAYER_MUTE : KIND_PLAYER_VOLUME);
}

static MprisPlayer *bus_add_player(BusDaemon *b, const char *busname) {
    if (b->n_players >= MAX_PLAYERS)
        return NULL;
    MprisPlayer *p = &b->players[b->n_players++];
    memset(p, 0, sizeof(*p));
    snprintf(p->busname, sizeof(p->busname), "%s", busname);
    mpris_short_name(busname, p->shortname, sizeof(p->shortname));
    snprintf(p->status, sizeof(p->status), "%s", "Stopped");
    return p;
}

static void bus_emit_player(MprisPlayer *p, enum EventKind kind);

static void emit_player_switch(BusDaemon *b, const char *name) {
    s_copy(b->focused_player, sizeof(b->focused_player), name ? name : "");
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "player-switch");
    cJSON_AddStringToObject(root, "kind", kind_name(KIND_PLAYER_SWITCH));
    cJSON_AddStringToObject(root, "name", name ? name : "");
    emit_event_json(root);
}

static void emit_player_and_switch(BusDaemon *b, const char *name, enum EventKind kind) {
    if (!name) {
        b->focused_player[0] = '\0';
        return;
    }
    emit_player_switch(b, name);
    MprisPlayer *p = bus_find_by_name(b, name);
    if (p) {
        bus_emit_player(p, kind);
    } else {
    }
}

static void bus_remove_player(BusDaemon *b, const char *busname) {
    for (int i = 0; i < b->n_players; i++) {
        if (strcmp(b->players[i].busname, busname) == 0) {
            bool was_focused = strcmp(b->players[i].shortname, b->focused_player) == 0;
            MprisPlayer gone = {0};
            s_copy(gone.shortname, sizeof(gone.shortname), b->players[i].shortname);
            s_copy(gone.status, sizeof(gone.status), "Stopped");
            push_player_event(&gone, KIND_PLAYER_REMOVED);
            b->players[i] = b->players[--b->n_players];
            if (b->n_players == 0) {
                b->focused_player[0] = '\0';
            } else if (was_focused) {
                emit_player_and_switch(b, b->players[0].shortname, KIND_PLAYER);
            }
            return;
        }
    }
}

static void bus_emit_player(MprisPlayer *p, enum EventKind kind) {
    push_player_event(p, kind);
}

/* Fetch player state from D-Bus */

/* If any player matched a stream but has no title yet, fetch full
 * metadata now and re-emit. Called from the main loop, where D-Bus
 * calls are safe. */
void bus_flush_pending_fetches(BusDaemon *b) {
    MprisPlayer pending[MAX_PLAYERS];
    int n_pending = 0;

    for (int i = 0; i < b->n_players && n_pending < MAX_PLAYERS; i++) {
        if (b->players[i].needs_fetch) {
            b->players[i].needs_fetch = false;
            pending[n_pending++] = b->players[i];
        }
    }

    for (int i = 0; i < n_pending; i++) {
        MprisPlayer *p = &pending[i];
        mpris_fetch_player_state(b->bus, p);

        MprisPlayer *orig = bus_find_by_busname(b, p->busname);
        if (orig) {
            enum EventKind kind = player_change_kind(orig, p);
            player_apply(orig, p);
            bus_emit_player(orig, kind);
        }
    }
}

/* D-Bus signal handlers */

int on_properties_changed(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    BusDaemon *b = userdata;
    (void)err;

    const char *sender = sd_bus_message_get_sender(m);
    if (!sender)
        return 0;

    const char *iface = NULL;
    if (sd_bus_message_read(m, "s", &iface) < 0)
        return 0;
    if (strcmp(iface, MPRIS_PLAYER_IF) != 0)
        return 0;

    char busname[256] = {0};
    MprisPlayer tmp = {0};
    MprisPlayer *p = bus_find_by_unique(b, sender);
    if (p) {
        s_copy(busname, sizeof(busname), p->busname);
        tmp = *p;
    }

    if (!busname[0])
        return 0;

    mpris_fetch_player_state(b->bus, &tmp);

    MprisPlayer *orig = bus_find_by_busname(b, busname);
    if (orig) {
        enum EventKind kind = player_change_kind(orig, &tmp);
        player_apply(orig, &tmp);
        bus_emit_player(orig, kind);
    }
    return 0;
}

int on_name_owner_changed(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    BusDaemon *b = userdata;
    (void)err;

    const char *name = NULL, *old_owner = NULL, *new_owner = NULL;
    if (sd_bus_message_read(m, "sss", &name, &old_owner, &new_owner) < 0)
        return 0;

    if (strncmp(name, MPRIS_PREFIX, strlen(MPRIS_PREFIX)) != 0)
        return 0;

    if (strlen(new_owner) > 0 && strlen(old_owner) == 0) {
        char busname[256] = {0};
        MprisPlayer tmp = {0};
        MprisPlayer *p = bus_add_player(b, name);
        if (p) {
            s_copy(busname, sizeof(busname), p->busname);
            tmp = *p;
        }

        if (!busname[0])
            return 0;

        mpris_resolve_unique(b->bus, &tmp);
        mpris_resolve_pid(b->bus, &tmp);
        mpris_fetch_player_state(b->bus, &tmp);

        MprisPlayer *orig = bus_find_by_busname(b, busname);
        if (orig) {
            player_apply(orig, &tmp);
            if (!b->focused_player[0])
                emit_player_and_switch(b, orig->shortname, KIND_PLAYER_ADDED);
            else
                bus_emit_player(orig, KIND_PLAYER_ADDED);
        }
    } else if (strlen(old_owner) > 0 && strlen(new_owner) == 0) {
        bus_remove_player(b, name);
    }
    return 0;
}

int on_player_switched(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    BusDaemon *b = userdata;
    (void)err;
    const char *name = NULL;
    if (sd_bus_message_read(m, "s", &name) < 0)
        return 0;

    if (!name || !name[0] || strcmp(name, b->focused_player) == 0) {
        return 0;
    }

    emit_player_and_switch(b, name, KIND_PLAYER);
    return 0;
}

/* Discover existing players at startup */

void bus_discover_players(BusDaemon *b) {
    sd_bus_message *reply = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    int r;

    r = sd_bus_call_method(b->bus, DBUS_NAME, DBUS_PATH, DBUS_NAME, "ListNames", &err, &reply,
                           NULL);
    sd_bus_error_free(&err);
    if (r < 0)
        return;

    r = sd_bus_message_enter_container(reply, 'a', "s");
    if (r < 0) {
        sd_bus_message_unref(reply);
        return;
    }

    const char *bname;
    while (sd_bus_message_read_basic(reply, 's', &bname) > 0) {
        if (strncmp(bname, MPRIS_PREFIX, strlen(MPRIS_PREFIX)) != 0)
            continue;

        sd_bus_message *sreply = NULL;
        sd_bus_error serr = SD_BUS_ERROR_NULL;
        r = sd_bus_call_method(b->bus, bname, MPRIS_PATH, MPRIS_PROPS_IF, "Get", &serr, &sreply,
                               "ss", MPRIS_PLAYER_IF, "PlaybackStatus");
        sd_bus_error_free(&serr);
        if (r < 0)
            continue;

        const char *status = NULL;
        sd_bus_message_read(sreply, "v", "s", &status);
        int active = status && (strcmp(status, "Playing") == 0 || strcmp(status, "Paused") == 0);
        sd_bus_message_unref(sreply);
        if (!active)
            continue;

        MprisPlayer *p = bus_add_player(b, bname);
        if (p) {
            mpris_resolve_unique(b->bus, p);
            mpris_resolve_pid(b->bus, p);
            mpris_fetch_player_state(b->bus, p);
        }
    }
    sd_bus_message_exit_container(reply);
    sd_bus_message_unref(reply);

    if (b->n_players > 0 && !b->focused_player[0]) {
        emit_player_and_switch(b, b->players[0].shortname, KIND_PLAYER);
    }
}

/* Signal handling */

bool daemon_stream_has_player(const char *name) {
    if (!g_bus)
        return false;
    for (int i = 0; i < g_bus->n_players; i++) {
        if (strcasecmp(g_bus->players[i].shortname, name) == 0) {
            return true;
        }
    }
    return false;
}
