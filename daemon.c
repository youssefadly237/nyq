#include "daemon.h"
#include "util.h"
#include "sock.h"
#include "mpris.h"
#include "pw.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <math.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <pthread.h>
#include <poll.h>
#include <time.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>

#include <pipewire/pipewire.h>
#include <pipewire/device.h>
#include <pipewire/extensions/metadata.h>
#include <spa/param/props.h>
#include <spa/param/route.h>
#include <spa/pod/parser.h>
#include <spa/pod/builder.h>

#include <systemd/sd-bus.h>
#include <cJSON.h>

/* Constants */

#define MAX_SINKS 32
#define MAX_STREAMS 64
#define MAX_PW_CLIENTS 64
#define MAX_PLAYERS MPRIS_MAX_PLAYERS
#define MAX_CLIENTS SOCK_MAX_CLIENTS
#define EVENT_QUEUE_SIZE 64

#define WAKEUP_BYTE 'e'

#define MPRIS_PREFIX "org.mpris.MediaPlayer2."
#define MPRIS_PATH "/org/mpris/MediaPlayer2"
#define MPRIS_PLAYER_IF "org.mpris.MediaPlayer2.Player"
#define MPRIS_PROPS_IF "org.freedesktop.DBus.Properties"
#define DBUS_NAME "org.freedesktop.DBus"
#define DBUS_PATH "/org/freedesktop/DBus"

/* Event queue (PW thread -> main thread) */

typedef struct {
    char *json;
    char kind[32];
    bool internal;
} Event;

typedef struct {
    Event items[EVENT_QUEUE_SIZE];
    int head, tail;
    pthread_mutex_t lock;
} EventQueue;

static EventQueue eq = {.lock = PTHREAD_MUTEX_INITIALIZER};

/* Takes ownership of json. */
static void eq_push(char *json, const char *kind, bool internal) {
    pthread_mutex_lock(&eq.lock);
    int next = (eq.tail + 1) % EVENT_QUEUE_SIZE;
    if (next != eq.head) {
        eq.items[eq.tail].json = json;
        s_copy(eq.items[eq.tail].kind, sizeof(eq.items[eq.tail].kind), kind ? kind : "");
        eq.items[eq.tail].internal = internal;
        json = NULL;
        eq.tail = next;
    }
    pthread_mutex_unlock(&eq.lock);

    if (json) {
        static bool warned = false;
        if (!warned) {
            log_warn("event queue full, dropping events");
            warned = true;
        }
        free(json);
    }
}

/* Copies the oldest event out; the caller frees ev->json. */
static bool eq_pop(Event *ev) {
    pthread_mutex_lock(&eq.lock);
    if (eq.head == eq.tail) {
        pthread_mutex_unlock(&eq.lock);
        return false;
    }
    *ev = eq.items[eq.head];
    eq.items[eq.head].json = NULL;
    eq.head = (eq.head + 1) % EVENT_QUEUE_SIZE;
    pthread_mutex_unlock(&eq.lock);
    return true;
}

/* Every kind we put on the wire. The eww scripts match these strings. */
enum EventKind {
    KIND_SNAPSHOT,
    KIND_LINK,
    KIND_SINK,
    KIND_SINK_ADDED,
    KIND_SINK_REMOVED,
    KIND_SINK_VOLUME,
    KIND_SINK_MUTE,
    KIND_DEFAULT_SINK,
    KIND_STREAM_ADDED,
    KIND_STREAM_REMOVED,
    KIND_STREAM_MOVED,
    KIND_STREAM_SWITCH,
    KIND_PLAYER,
    KIND_PLAYER_ADDED,
    KIND_PLAYER_REMOVED,
    KIND_PLAYER_SWITCH,
    KIND_SONG_CHANGE,
    KIND_PLAYER_STATUS,
    KIND_PLAYER_VOLUME,
    KIND_PLAYER_MUTE,
    KIND_PLAYER_LOOP,
    KIND_PLAYER_SHUFFLE,
    KIND_PLAYER_POSITION,
    KIND_MAX
};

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

static const char *kind_name(enum EventKind kind) {
    const char *name = kind < KIND_MAX ? event_kind_names[kind] : NULL;
    return name ? name : "unknown";
}

/* JSON helpers using cJSON */

/* Serialize a cJSON object to a newline-terminated string and push
 * it onto the event queue. Frees root. */
static void eq_push_json_ex(cJSON *root, bool internal) {
    cJSON *kind = cJSON_GetObjectItemCaseSensitive(root, "kind");
    if (!cJSON_IsString(kind))
        kind = cJSON_GetObjectItemCaseSensitive(root, "type");
    char kind_name[32] = "";
    if (cJSON_IsString(kind) && kind->valuestring)
        s_copy(kind_name, sizeof(kind_name), kind->valuestring);

    char *line = json_line(root);
    cJSON_Delete(root);
    if (line)
        eq_push(line, kind_name, internal);
}

static void eq_push_json(cJSON *root) {
    eq_push_json_ex(root, false);
}

/* Event that only refreshes snapshot clients (e.g. link changes). */
static void eq_push_internal(enum EventKind kind) {
    eq_push(NULL, kind_name(kind), true);
}

static void push_sink_switch_event(const char *name) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "sink-switch");
    cJSON_AddStringToObject(root, "kind", kind_name(KIND_DEFAULT_SINK));
    cJSON_AddStringToObject(root, "name", name);
    eq_push_json(root);
}

static cJSON *player_to_json(const MprisPlayer *p) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "player");
    mpris_player_add_json(root, p);
    return root;
}

static void push_player_event(const MprisPlayer *p, enum EventKind kind) {
    cJSON *root = player_to_json(p);
    cJSON_AddStringToObject(root, "kind", kind_name(kind));
    eq_push_json(root);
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

/* PipeWire daemon state */

typedef struct {
    uint32_t id;
    pid_t pid;
    char app_name[128];
    char app_id[128];
    char process_binary[128];
} DaemonPwClient;

enum NodeChange {
    NODE_CHANGE_VOLUME,
    NODE_CHANGE_MUTE,
};

/* Fields shared by every tracked node */
typedef struct {
    uint32_t id;
    struct pw_node *node;
    struct spa_hook proxy_listener;
    struct spa_hook node_listener;
    float level;
    float desired_level;
    bool has_desired;
    float sent_level;
    bool has_sent;
    bool muted;
    uint32_t n_channels;
    bool subscribed;
    enum NodeChange change; /* set before emit */
    void (*emit)(void *self);
} DaemonNode;

typedef struct {
    DaemonNode base;
    uint32_t device_id;
    char name[256];
    char nick[256];
    struct pw_device *device;
    struct spa_hook device_listener;
    struct spa_hook device_proxy_listener;
    int route_index;
    int card_device;
} DaemonSink;

typedef struct {
    DaemonNode base;
    uint32_t client_id;
    pid_t pid;
    char name[128];
    char node_name[256];
    char title[256];
    char artist[256];
    char last_sink[256];
} DaemonStream;

static cJSON *sink_to_json(const DaemonSink *sink, bool is_default) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "sink");
    cJSON_AddStringToObject(root, "name", sink->name);
    if (sink->nick[0])
        cJSON_AddStringToObject(root, "nick", sink->nick);
    cJSON_AddNumberToObject(root, "level", (double)sink->base.level);
    cJSON_AddBoolToObject(root, "muted", sink->base.muted);
    cJSON_AddStringToObject(root, "icon", volume_icon(sink->base.level, sink->base.muted));
    cJSON_AddBoolToObject(root, "default", is_default);
    return root;
}

static void push_sink_event(const DaemonSink *sink, bool is_default, enum EventKind kind) {
    cJSON *root = sink_to_json(sink, is_default);
    cJSON_AddStringToObject(root, "kind", kind_name(kind));
    eq_push_json(root);
}

static cJSON *stream_to_json(const DaemonStream *stream, const char *event) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "stream");
    cJSON_AddStringToObject(root, "name", stream->name);
    cJSON_AddStringToObject(root, "event", event);
    if (stream->title[0])
        cJSON_AddStringToObject(root, "title", stream->title);
    if (stream->artist[0])
        cJSON_AddStringToObject(root, "artist", stream->artist);
    return root;
}

static void push_stream_event(const DaemonStream *stream, enum EventKind kind) {
    const char *event = kind == KIND_STREAM_ADDED ? "added" : "removed";
    cJSON *root = stream_to_json(stream, event);
    cJSON_AddStringToObject(root, "kind", kind_name(kind));
    eq_push_json(root);
}

typedef struct {
    struct pw_thread_loop *loop;
    struct pw_context *ctx;
    struct pw_core *core;
    struct pw_registry *registry;

    struct spa_hook registry_listener;
    struct spa_hook metadata_listener;

    struct pw_metadata *metadata;

    DaemonSink sinks[MAX_SINKS];
    int n_sinks;
    char default_name[256];

    DaemonStream streams[MAX_STREAMS];
    int n_streams;
    uint32_t focused_stream_id;

    PwLinkMap links;

    DaemonPwClient clients[MAX_PW_CLIENTS];
    int n_pw_clients;

    int wakeup_fd;
} PwDaemon;

static PwDaemon *g_pw = NULL;

/* Forward declarations */

static int daemon_focused_stream_index(PwDaemon *d, const char *bus_focused_name);
static void daemon_sink_send_volume(DaemonSink *sink, float level);
static void daemon_advance_focus(PwDaemon *d, int dir, int exclude_idx);
static void pw_bind_sink_device(PwDaemon *d, DaemonSink *sink);
static void pw_subscribe_sink(DaemonSink *sink);
static void pw_subscribe_stream(DaemonStream *stream);
static void push_stream_player_event(DaemonStream *stream, double volume, bool muted,
                                     enum NodeChange change);

static void notify_main_thread(int fd) {
    char b = WAKEUP_BYTE;
    ssize_t r = write(fd, &b, 1);
    (void)r;
}

static DaemonPwClient *pw_find_client(PwDaemon *d, uint32_t id) {
    for (int i = 0; i < d->n_pw_clients; i++) {
        if (d->clients[i].id == id)
            return &d->clients[i];
    }
    return NULL;
}

static void pw_update_stream_metadata(PwDaemon *d, DaemonStream *stream,
                                      const struct spa_dict *props) {
    const char *app_name = props ? spa_dict_lookup(props, PW_KEY_APP_NAME) : NULL;
    const char *process_binary = props ? spa_dict_lookup(props, PW_KEY_APP_PROCESS_BINARY) : NULL;
    const char *app_id = props ? spa_dict_lookup(props, PW_KEY_APP_ID) : NULL;
    const char *media_name = props ? spa_dict_lookup(props, PW_KEY_MEDIA_NAME) : NULL;
    const char *media_title = props ? spa_dict_lookup(props, PW_KEY_MEDIA_TITLE) : NULL;
    const char *media_artist = props ? spa_dict_lookup(props, PW_KEY_MEDIA_ARTIST) : NULL;
    const char *pid_str = props ? spa_dict_lookup(props, PW_KEY_APP_PROCESS_ID) : NULL;

    if (pid_str && stream->pid == 0) {
        pid_t new_pid = (pid_t)strtol(pid_str, NULL, 10);
        if (new_pid > 0)
            stream->pid = new_pid;
    }

    DaemonPwClient *client = stream->client_id ? pw_find_client(d, stream->client_id) : NULL;
    if (!app_name && client && client->app_name[0])
        app_name = client->app_name;
    if (!process_binary && client && client->process_binary[0])
        process_binary = client->process_binary;
    if (!app_id && client && client->app_id[0])
        app_id = client->app_id;

    const char *src;
    if (app_name && app_name[0])
        src = app_name;
    else if (process_binary && process_binary[0])
        src = process_binary;
    else if (app_id && app_id[0])
        src = app_id;
    else if (media_name && media_name[0])
        src = media_name;
    else
        src = stream->node_name;

    size_t i = 0;
    for (; src[i] && i + 1 < sizeof(stream->name); i++)
        stream->name[i] = (char)tolower((unsigned char)src[i]);
    stream->name[i] = '\0';
    if (i == 0)
        snprintf(stream->name, sizeof(stream->name), "%s", "player");

    if (media_title && media_title[0]) {
        snprintf(stream->title, sizeof(stream->title), "%s", media_title);
    }
    if (media_artist && media_artist[0]) {
        snprintf(stream->artist, sizeof(stream->artist), "%s", media_artist);
    }
}

/* Device param callback */

static void on_device_param_daemon(void *data, int seq, uint32_t id, uint32_t index, uint32_t next,
                                   const struct spa_pod *param) {
    DaemonSink *sink = data;
    (void)seq;
    (void)index;
    (void)next;
    if (id != SPA_PARAM_Route || !param)
        return;

    uint32_t route_idx = 0, route_device = 0, direction = UINT32_MAX;
    if (pw_parse_route(param, &route_idx, &route_device, &direction) == 0 &&
        direction == (uint32_t)SPA_DIRECTION_OUTPUT) {
        sink->route_index = (int)route_idx;
        sink->card_device = (int)route_device;
    }
}

static const struct pw_device_events device_events_daemon = {
    PW_VERSION_DEVICE_EVENTS,
    .param = on_device_param_daemon,
};

/* One step toward the target: rapid scrolls must not jump the device
 * straight to the accumulated desired level in a single apply. */
static float daemon_step_toward(float actual, float desired) {
    if (desired > actual) {
        float up = volume_step(actual, +5);
        return up < desired ? up : desired;
    }
    if (desired < actual) {
        float dn = volume_step(actual, -5);
        return dn > desired ? dn : desired;
    }
    return desired;
}

/* Sink node param callback */

static void on_node_param_daemon(void *data, int seq, uint32_t id, uint32_t index, uint32_t next,
                                 const struct spa_pod *param) {
    DaemonNode *obj = data;
    (void)seq;
    (void)index;
    (void)next;
    if (id != SPA_PARAM_Props || !param)
        return;

    const float *vols = NULL;
    uint32_t n_vals = 0;
    bool muted = obj->muted;

    bool have_volumes = pw_parse_volumes(param, &vols, &n_vals, &muted) == 0;
    if (!have_volumes && obj->n_channels == 0)
        return;

    float new_level = obj->level;
    uint32_t new_channels = obj->n_channels;
    if (have_volumes) {
        new_level = linear_to_perceptual(vols[0]);
        new_channels = n_vals;
    }

    /* echo reached the target: later steps base on level again */
    if (have_volumes && obj->has_desired && fabsf(new_level - obj->desired_level) < 0.01f)
        obj->has_desired = false;

    /* previous send echoed: release the next step toward desired */
    if (have_volumes && obj->has_sent && fabsf(new_level - obj->sent_level) < 0.01f) {
        obj->has_sent = false;
        if (obj->has_desired && fabsf(obj->desired_level - obj->sent_level) >= 0.01f)
            daemon_sink_send_volume(SPA_CONTAINER_OF(obj, DaemonSink, base),
                                    daemon_step_toward(new_level, obj->desired_level));
    }

    if (new_level == obj->level && muted == obj->muted && obj->n_channels == new_channels)
        return;

    /* the first Props is the node's initial state, already announced by
     * sink-added/stream-added - not reported as a change */
    bool initial = obj->n_channels == 0;

    obj->change = muted != obj->muted ? NODE_CHANGE_MUTE : NODE_CHANGE_VOLUME;
    obj->level = new_level;
    obj->muted = muted;
    obj->n_channels = new_channels;

    if (initial || !g_pw || !obj->emit)
        return;

    obj->emit(obj);
    notify_main_thread(g_pw->wakeup_fd);
}

static void on_sink_info_daemon(void *data, const struct pw_node_info *info) {
    DaemonSink *sink = data;
    if (!info || !info->props)
        return;
    const char *n = spa_dict_lookup(info->props, PW_KEY_NODE_NICK);
    if (n && strcmp(sink->nick, n) != 0) {
        snprintf(sink->nick, sizeof(sink->nick), "%s", n);
        if (g_pw) {
            bool def = strcmp(sink->name, g_pw->default_name) == 0;
            push_sink_event(sink, def, KIND_SINK);
            notify_main_thread(g_pw->wakeup_fd);
        }
    }
}

static const struct pw_node_events node_events_daemon = {
    PW_VERSION_NODE_EVENTS,
    .info = on_sink_info_daemon,
    .param = on_node_param_daemon,
};

/* Per-type emit callbacks used by on_node_param_daemon() */

static void sink_emit(void *self) {
    DaemonSink *sink = self;
    bool is_default = strcmp(sink->name, g_pw->default_name) == 0;
    enum EventKind kind = sink->base.change == NODE_CHANGE_MUTE ? KIND_SINK_MUTE : KIND_SINK_VOLUME;
    push_sink_event(sink, is_default, kind);
}

static void stream_emit(void *self) {
    DaemonStream *stream = self;
    push_stream_player_event(stream, (double)stream->base.level, stream->base.muted,
                             stream->base.change);
}

/* Re-run name resolution whenever PipeWire delivers updated node props.
 * This fires after on_global_daemon, so late-arriving application.name
 * values (e.g. Spotify's "audio-src" node) get fixed up before any
 * volume param callbacks fire. */
static void on_stream_info_daemon(void *data, const struct pw_node_info *info) {
    DaemonStream *stream = data;
    if (!info || !info->props || !g_pw)
        return;
    pw_update_stream_metadata(g_pw, stream, info->props);
}

static const struct pw_node_events stream_node_events_daemon = {
    PW_VERSION_NODE_EVENTS,
    .info = on_stream_info_daemon,
    .param = on_node_param_daemon,
};

/* Metadata callback */

static int on_metadata_property_daemon(void *data, uint32_t subject, const char *key,
                                       const char *type, const char *value) {
    PwDaemon *d = data;
    (void)type;
    if (subject != PW_ID_CORE || !key || !value)
        return 0;
    if (strcmp(key, "default.audio.sink") != 0)
        return 0;

    char new_name[256] = {0};
    parse_name_json(value, new_name, sizeof(new_name));
    if (strcmp(new_name, d->default_name) == 0)
        return 0;

    snprintf(d->default_name, sizeof(d->default_name), "%s", new_name);
    push_sink_switch_event(new_name);

    /* emit new default's current state */
    for (int i = 0; i < d->n_sinks; i++) {
        if (d->sinks[i].base.id == 0)
            continue;
        if (strcmp(d->sinks[i].name, new_name) == 0) {
            push_sink_event(&d->sinks[i], true, KIND_DEFAULT_SINK);
            break;
        }
    }

    notify_main_thread(d->wakeup_fd);
    return 0;
}

static const struct pw_metadata_events metadata_events_daemon = {
    PW_VERSION_METADATA_EVENTS,
    .property = on_metadata_property_daemon,
};

/* Registry callbacks */

static void pw_subscribe_sink(DaemonSink *sink) {
    if (sink->base.subscribed || !sink->base.node)
        return;
    uint32_t ids[] = {SPA_PARAM_Props};
    pw_node_subscribe_params(sink->base.node, ids, 1);
    pw_node_enum_params(sink->base.node, 0, SPA_PARAM_Props, 0, 1, NULL);
    if (sink->device)
        pw_device_enum_params(sink->device, 0, SPA_PARAM_Route, 0, -1, NULL);
    sink->base.subscribed = true;
}

static void pw_subscribe_stream(DaemonStream *stream) {
    if (stream->base.subscribed || !stream->base.node)
        return;
    uint32_t ids[] = {SPA_PARAM_Props};
    pw_node_subscribe_params(stream->base.node, ids, 1);
    pw_node_enum_params(stream->base.node, 0, SPA_PARAM_Props, 0, 1, NULL);
    stream->base.subscribed = true;
}

static void on_device_proxy_removed(void *data) {
    DaemonSink *sink = data;
    pw_proxy_destroy((struct pw_proxy *)sink->device);
}

static void on_device_proxy_destroy(void *data) {
    DaemonSink *sink = data;
    spa_hook_remove(&sink->device_proxy_listener);
    spa_hook_remove(&sink->device_listener);
    sink->device = NULL;
    sink->route_index = -1;
    sink->card_device = -1;
}

static const struct pw_proxy_events device_proxy_events = {
    PW_VERSION_PROXY_EVENTS,
    .removed = on_device_proxy_removed,
    .destroy = on_device_proxy_destroy,
};

static void pw_bind_sink_device(PwDaemon *d, DaemonSink *sink) {
    sink->device = NULL;
    sink->route_index = -1;
    sink->card_device = -1;
    if (sink->device_id == 0)
        return;

    sink->device = (struct pw_device *)pw_registry_bind(
        d->registry, sink->device_id, PW_TYPE_INTERFACE_Device, PW_VERSION_DEVICE, 0);
    if (sink->device) {
        pw_device_add_listener(sink->device, &sink->device_listener, &device_events_daemon, sink);
        pw_proxy_add_listener((struct pw_proxy *)sink->device, &sink->device_proxy_listener,
                              &device_proxy_events, sink);
    }
}

/* Proxy lifecycle events (matching pw-mon.c, pw-top.c pattern).
 * DaemonNode is the first member of both tracked types. */

static void on_node_proxy_removed(void *data) {
    DaemonNode *obj = data;
    pw_proxy_destroy((struct pw_proxy *)obj->node);
}

static void on_node_proxy_destroy(void *data) {
    DaemonNode *obj = data;
    spa_hook_remove(&obj->proxy_listener);
    spa_hook_remove(&obj->node_listener);
    obj->node = NULL;
}

static const struct pw_proxy_events node_proxy_events = {
    PW_VERSION_PROXY_EVENTS,
    .removed = on_node_proxy_removed,
    .destroy = on_node_proxy_destroy,
};

static void on_global_daemon(void *data, uint32_t id, uint32_t permissions, const char *type,
                             uint32_t version, const struct spa_dict *props) {
    PwDaemon *d = data;
    (void)permissions;
    (void)version;

    if (strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0) {
        const char *name = spa_dict_lookup(props, PW_KEY_METADATA_NAME);
        if (name && strcmp(name, "default") == 0 && !d->metadata) {
            d->metadata = pw_registry_bind(d->registry, id, PW_TYPE_INTERFACE_Metadata,
                                           PW_VERSION_METADATA, 0);
            if (d->metadata)
                pw_metadata_add_listener(d->metadata, &d->metadata_listener,
                                         &metadata_events_daemon, d);
        }
        return;
    }

    if (strcmp(type, PW_TYPE_INTERFACE_Link) == 0) {
        if (pw_link_map_add(&d->links, id, props)) {
            const char *out_str = spa_dict_lookup(props, PW_KEY_LINK_OUTPUT_NODE);
            const char *in_str = spa_dict_lookup(props, PW_KEY_LINK_INPUT_NODE);
            uint32_t out_node = out_str ? (uint32_t)strtoul(out_str, NULL, 10) : 0;
            uint32_t in_node = in_str ? (uint32_t)strtoul(in_str, NULL, 10) : 0;

            DaemonStream *st = NULL;
            for (int i = 0; i < d->n_streams; i++)
                if (d->streams[i].base.id == out_node) {
                    st = &d->streams[i];
                    break;
                }
            DaemonSink *sk = NULL;
            for (int i = 0; i < d->n_sinks; i++)
                if (d->sinks[i].base.id == in_node) {
                    sk = &d->sinks[i];
                    break;
                }

            if (st && sk) {
                if (st->last_sink[0] && strcmp(st->last_sink, sk->name) != 0) {
                    cJSON *root = stream_to_json(st, "moved");
                    cJSON_AddStringToObject(root, "kind", kind_name(KIND_STREAM_MOVED));
                    cJSON_AddStringToObject(root, "sink", sk->nick[0] ? sk->nick : sk->name);
                    eq_push_json(root);
                }
                s_copy(st->last_sink, sizeof(st->last_sink), sk->name);
            }
            eq_push_internal(KIND_LINK);
            notify_main_thread(d->wakeup_fd);
        }
        return;
    }

    if (strcmp(type, PW_TYPE_INTERFACE_Client) == 0) {
        if (d->n_pw_clients >= MAX_PW_CLIENTS)
            return;

        DaemonPwClient *client = &d->clients[d->n_pw_clients++];
        memset(client, 0, sizeof(*client));
        client->id = id;

        const char *pid_str = spa_dict_lookup(props, PW_KEY_SEC_PID);
        if (pid_str)
            client->pid = (pid_t)strtol(pid_str, NULL, 10);

        const char *app_name = spa_dict_lookup(props, PW_KEY_APP_NAME);
        const char *app_id = spa_dict_lookup(props, PW_KEY_APP_ID);
        const char *process_binary = spa_dict_lookup(props, PW_KEY_APP_PROCESS_BINARY);
        if (app_name)
            snprintf(client->app_name, sizeof(client->app_name), "%s", app_name);
        if (app_id)
            snprintf(client->app_id, sizeof(client->app_id), "%s", app_id);
        if (process_binary)
            snprintf(client->process_binary, sizeof(client->process_binary), "%s", process_binary);
        return;
    }

    if (strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
        const char *media_class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
        const char *node_name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
        if (!media_class)
            return;

        if (strcmp(media_class, "Stream/Output/Audio") == 0) {
            int idx = -1;
            for (int i = 0; i < MAX_STREAMS; i++) {
                if (d->streams[i].base.id == 0) {
                    idx = i;
                    break;
                }
            }
            if (idx < 0)
                return;

            DaemonStream *stream = &d->streams[idx];
            if (idx >= d->n_streams)
                d->n_streams = idx + 1;
            memset(stream, 0, sizeof(*stream));
            stream->base.id = id;
            stream->base.emit = stream_emit;

            const char *client_str = spa_dict_lookup(props, PW_KEY_CLIENT_ID);
            stream->client_id = client_str ? (uint32_t)strtoul(client_str, NULL, 10) : 0;

            const char *s = node_name ? node_name : "player";
            snprintf(stream->node_name, sizeof(stream->node_name), "%s", s);

            const char *pid_str = spa_dict_lookup(props, PW_KEY_APP_PROCESS_ID);
            stream->pid = pid_str ? (pid_t)strtol(pid_str, NULL, 10) : 0;

            pw_update_stream_metadata(d, stream, props);

            stream->base.node =
                pw_registry_bind(d->registry, id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0);
            if (stream->base.node) {
                pw_node_add_listener(stream->base.node, &stream->base.node_listener,
                                     &stream_node_events_daemon, stream);
                pw_proxy_add_listener((struct pw_proxy *)stream->base.node,
                                      &stream->base.proxy_listener, &node_proxy_events, stream);
            }

            pw_subscribe_stream(stream);
            push_stream_event(stream, KIND_STREAM_ADDED);
            notify_main_thread(d->wakeup_fd);
            return;
        }

        if (!node_name || strcmp(media_class, "Audio/Sink") != 0)
            return;
        int idx = -1;
        for (int i = 0; i < MAX_SINKS; i++) {
            if (d->sinks[i].base.id == 0) {
                idx = i;
                break;
            }
        }
        if (idx < 0)
            return;

        DaemonSink *sink = &d->sinks[idx];
        if (idx >= d->n_sinks)
            d->n_sinks = idx + 1;
        memset(sink, 0, sizeof(*sink));
        sink->base.id = id;
        sink->base.emit = sink_emit;
        sink->route_index = -1;
        sink->card_device = -1;

        const char *dev_str = spa_dict_lookup(props, "device.id");
        sink->device_id = dev_str ? (uint32_t)strtoul(dev_str, NULL, 10) : 0;

        snprintf(sink->name, sizeof(sink->name), "%s", node_name);
        {
            const char *n = spa_dict_lookup(props, PW_KEY_NODE_NICK);
            if (n)
                snprintf(sink->nick, sizeof(sink->nick), "%s", n);
        }

        sink->base.node =
            pw_registry_bind(d->registry, id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0);
        if (sink->base.node) {
            pw_node_add_listener(sink->base.node, &sink->base.node_listener, &node_events_daemon,
                                 sink);
            pw_proxy_add_listener((struct pw_proxy *)sink->base.node, &sink->base.proxy_listener,
                                  &node_proxy_events, sink);
        }

        pw_bind_sink_device(d, sink);
        pw_subscribe_sink(sink);

        bool is_def = strcmp(sink->name, d->default_name) == 0;
        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "type", "sink");
        cJSON_AddStringToObject(root, "name", sink->name);
        if (sink->nick[0])
            cJSON_AddStringToObject(root, "nick", sink->nick);
        cJSON_AddStringToObject(root, "event", "added");
        cJSON_AddStringToObject(root, "kind", kind_name(KIND_SINK_ADDED));
        cJSON_AddBoolToObject(root, "default", is_def);
        eq_push_json(root);
        notify_main_thread(d->wakeup_fd);
    }
}

static void on_global_remove_daemon(void *data, uint32_t id) {
    PwDaemon *d = data;

    for (int i = 0; i < d->n_sinks; i++) {
        if (d->sinks[i].base.id == id) {
            cJSON *root = cJSON_CreateObject();
            cJSON_AddStringToObject(root, "type", "sink");
            cJSON_AddStringToObject(root, "name", d->sinks[i].name);
            if (d->sinks[i].nick[0])
                cJSON_AddStringToObject(root, "nick", d->sinks[i].nick);
            cJSON_AddStringToObject(root, "event", "removed");
            cJSON_AddStringToObject(root, "kind", kind_name(KIND_SINK_REMOVED));
            eq_push_json(root);
            notify_main_thread(d->wakeup_fd);

            /* destroying here runs the proxy destroy callbacks now, so the
             * slot cannot be reused while its hooks are still live */
            if (d->sinks[i].base.node)
                pw_proxy_destroy((struct pw_proxy *)d->sinks[i].base.node);
            if (d->sinks[i].device)
                pw_proxy_destroy((struct pw_proxy *)d->sinks[i].device);
            d->sinks[i].base.id = 0;
            break;
        }
    }

    for (int i = 0; i < d->n_streams; i++) {
        if (d->streams[i].base.id == id) {
            if (d->focused_stream_id == id)
                daemon_advance_focus(d, +1, i);
            push_stream_event(&d->streams[i], KIND_STREAM_REMOVED);
            d->streams[i].base.id = 0;
            notify_main_thread(d->wakeup_fd);
            if (d->streams[i].base.node)
                pw_proxy_destroy((struct pw_proxy *)d->streams[i].base.node);
            break;
        }
    }

    if (d->metadata && pw_proxy_get_bound_id((struct pw_proxy *)d->metadata) == id) {
        spa_hook_remove(&d->metadata_listener);
        pw_proxy_destroy((struct pw_proxy *)d->metadata);
        d->metadata = NULL;
    }

    if (pw_link_map_remove(&d->links, id)) {
        eq_push_internal(KIND_LINK);
        notify_main_thread(d->wakeup_fd);
    }

    for (int i = 0; i < d->n_pw_clients; i++) {
        if (d->clients[i].id == id) {
            d->clients[i] = d->clients[--d->n_pw_clients];
            break;
        }
    }
}

static const struct pw_registry_events registry_events_daemon = {
    PW_VERSION_REGISTRY_EVENTS,
    .global = on_global_daemon,
    .global_remove = on_global_remove_daemon,
};

/* MPRIS / D-Bus state */

typedef struct BusDaemon {
    sd_bus *bus;
    sd_bus_slot *props_slot;
    sd_bus_slot *name_slot;
    sd_bus_slot *switch_slot;
    MprisPlayer players[MAX_PLAYERS];
    int n_players;
    int wakeup_fd;
    char focused_player[64];
} BusDaemon;

static BusDaemon *g_bus = NULL;
static pthread_mutex_t g_bus_lock = PTHREAD_MUTEX_INITIALIZER;

/* Player helpers */

static MprisPlayer *bus_find_by_unique(BusDaemon *b, const char *unique) {
    for (int i = 0; i < b->n_players; i++)
        if (b->players[i].unique_name[0] && strcmp(b->players[i].unique_name, unique) == 0)
            return &b->players[i];
    return NULL;
}

static MprisPlayer *bus_find_by_pid(BusDaemon *b, pid_t pid) {
    if (pid <= 0)
        return NULL;
    for (int i = 0; i < b->n_players; i++)
        if (b->players[i].pid == pid)
            return &b->players[i];
    return NULL;
}

static MprisPlayer *bus_find_by_busname(BusDaemon *b, const char *busname) {
    for (int i = 0; i < b->n_players; i++)
        if (strcmp(b->players[i].busname, busname) == 0)
            return &b->players[i];
    return NULL;
}

static MprisPlayer *bus_find_by_name(BusDaemon *b, const char *name) {
    if (!name || !name[0])
        return NULL;
    for (int i = 0; i < b->n_players; i++) {
        if (name_match_rank(b->players[i].shortname, name) > 0)
            return &b->players[i];
    }
    return NULL;
}

/* Called from the PW thread. Looks up the MPRIS player by pid first,
 * then falls back to name matching, copies whatever metadata we already
 * have, and marks needs_fetch if the title is still empty so the main
 * thread can do a proper D-Bus round-trip. */
static void push_stream_player_event(DaemonStream *stream, double volume, bool muted,
                                     enum NodeChange change) {
    MprisPlayer event = {0};

    s_copy(event.shortname, sizeof(event.shortname), stream->name[0] ? stream->name : "player");
    s_copy(event.title, sizeof(event.title), stream->title);
    s_copy(event.artist, sizeof(event.artist), stream->artist);
    s_copy(event.status, sizeof(event.status), "Playing");
    event.volume = volume;

    pid_t pid = stream->pid;
    uint32_t client_id = stream->client_id;

    pthread_mutex_lock(&g_bus_lock);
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
    pthread_mutex_unlock(&g_bus_lock);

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

static void bus_emit_player(BusDaemon *b, MprisPlayer *p, enum EventKind kind);

static void emit_player_switch(BusDaemon *b, const char *name) {
    s_copy(b->focused_player, sizeof(b->focused_player), name ? name : "");
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "player-switch");
    cJSON_AddStringToObject(root, "kind", kind_name(KIND_PLAYER_SWITCH));
    cJSON_AddStringToObject(root, "name", name ? name : "");
    eq_push_json(root);
}

static void emit_player_and_switch(BusDaemon *b, const char *name, enum EventKind kind) {
    if (!name) {
        b->focused_player[0] = '\0';
        return;
    }
    emit_player_switch(b, name);
    MprisPlayer *p = bus_find_by_name(b, name);
    if (p) {
        bus_emit_player(b, p, kind);
    } else {
        notify_main_thread(b->wakeup_fd);
    }
}

static void bus_remove_player(BusDaemon *b, const char *busname) {
    pthread_mutex_lock(&g_bus_lock);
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
            notify_main_thread(b->wakeup_fd);
            pthread_mutex_unlock(&g_bus_lock);
            return;
        }
    }
    pthread_mutex_unlock(&g_bus_lock);
}

static void bus_emit_player(BusDaemon *b, MprisPlayer *p, enum EventKind kind) {
    push_player_event(p, kind);
    notify_main_thread(b->wakeup_fd);
}

/* Fetch player state from D-Bus */

/* If any player was matched by the PW thread but had no title yet,
 * fetch full metadata now and re-emit.  Called on the main thread only,
 * after draining the event queue, so D-Bus calls are safe here. */
static void bus_flush_pending_fetches(BusDaemon *b) {
    MprisPlayer pending[MAX_PLAYERS];
    int n_pending = 0;

    pthread_mutex_lock(&g_bus_lock);
    for (int i = 0; i < b->n_players && n_pending < MAX_PLAYERS; i++) {
        if (b->players[i].needs_fetch) {
            b->players[i].needs_fetch = false;
            pending[n_pending++] = b->players[i];
        }
    }
    pthread_mutex_unlock(&g_bus_lock);

    for (int i = 0; i < n_pending; i++) {
        MprisPlayer *p = &pending[i];
        mpris_fetch_player_state(b->bus, p);

        pthread_mutex_lock(&g_bus_lock);
        MprisPlayer *orig = bus_find_by_busname(b, p->busname);
        if (orig) {
            enum EventKind kind = player_change_kind(orig, p);
            player_apply(orig, p);
            bus_emit_player(b, orig, kind);
        }
        pthread_mutex_unlock(&g_bus_lock);
    }
}

/* D-Bus signal handlers */

static int on_properties_changed(sd_bus_message *m, void *userdata, sd_bus_error *err) {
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
    pthread_mutex_lock(&g_bus_lock);
    MprisPlayer *p = bus_find_by_unique(b, sender);
    if (p) {
        s_copy(busname, sizeof(busname), p->busname);
        tmp = *p;
    }
    pthread_mutex_unlock(&g_bus_lock);

    if (!busname[0])
        return 0;

    mpris_fetch_player_state(b->bus, &tmp);

    pthread_mutex_lock(&g_bus_lock);
    MprisPlayer *orig = bus_find_by_busname(b, busname);
    if (orig) {
        enum EventKind kind = player_change_kind(orig, &tmp);
        player_apply(orig, &tmp);
        bus_emit_player(b, orig, kind);
    }
    pthread_mutex_unlock(&g_bus_lock);
    return 0;
}

static int on_name_owner_changed(sd_bus_message *m, void *userdata, sd_bus_error *err) {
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
        pthread_mutex_lock(&g_bus_lock);
        MprisPlayer *p = bus_add_player(b, name);
        if (p) {
            s_copy(busname, sizeof(busname), p->busname);
            tmp = *p;
        }
        pthread_mutex_unlock(&g_bus_lock);

        if (!busname[0])
            return 0;

        mpris_resolve_unique(b->bus, &tmp);
        mpris_resolve_pid(b->bus, &tmp);
        mpris_fetch_player_state(b->bus, &tmp);

        pthread_mutex_lock(&g_bus_lock);
        MprisPlayer *orig = bus_find_by_busname(b, busname);
        if (orig) {
            player_apply(orig, &tmp);
            if (!b->focused_player[0])
                emit_player_and_switch(b, orig->shortname, KIND_PLAYER_ADDED);
            else
                bus_emit_player(b, orig, KIND_PLAYER_ADDED);
        }
        pthread_mutex_unlock(&g_bus_lock);
    } else if (strlen(old_owner) > 0 && strlen(new_owner) == 0) {
        bus_remove_player(b, name);
    }
    return 0;
}

static int on_player_switched(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    BusDaemon *b = userdata;
    (void)err;
    const char *name = NULL;
    if (sd_bus_message_read(m, "s", &name) < 0)
        return 0;

    pthread_mutex_lock(&g_bus_lock);
    if (!name || !name[0] || strcmp(name, b->focused_player) == 0) {
        pthread_mutex_unlock(&g_bus_lock);
        return 0;
    }

    emit_player_and_switch(b, name, KIND_PLAYER);
    pthread_mutex_unlock(&g_bus_lock);
    return 0;
}

/* Discover existing players at startup */

static void bus_discover_players(BusDaemon *b) {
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

        pthread_mutex_lock(&g_bus_lock);
        MprisPlayer *p = bus_add_player(b, bname);
        if (p) {
            mpris_resolve_unique(b->bus, p);
            mpris_resolve_pid(b->bus, p);
            mpris_fetch_player_state(b->bus, p);
        }
        pthread_mutex_unlock(&g_bus_lock);
    }
    sd_bus_message_exit_container(reply);
    sd_bus_message_unref(reply);

    if (b->n_players > 0 && !b->focused_player[0]) {
        pthread_mutex_lock(&g_bus_lock);
        emit_player_and_switch(b, b->players[0].shortname, KIND_PLAYER);
        pthread_mutex_unlock(&g_bus_lock);
    }
}

/* Signal handling */

/* Combined state for `listen --snapshot` consumers. */
static DaemonSink *stream_sink(PwDaemon *d, uint32_t stream_node) {
    uint32_t target = pw_link_map_target(&d->links, stream_node);
    for (int j = 0; target != 0 && j < d->n_sinks; j++)
        if (d->sinks[j].base.id == target)
            return &d->sinks[j];
    return NULL;
}

static bool daemon_stream_has_player(const char *name) {
    if (!g_bus)
        return false;
    pthread_mutex_lock(&g_bus_lock);
    for (int i = 0; i < g_bus->n_players; i++) {
        if (strcasecmp(g_bus->players[i].shortname, name) == 0) {
            pthread_mutex_unlock(&g_bus_lock);
            return true;
        }
    }
    pthread_mutex_unlock(&g_bus_lock);
    return false;
}

/* Alive stream indices sorted by name; player-backed only when any exist.
 * Caller holds the pw loop lock. */
static int daemon_focus_candidates(PwDaemon *d, int *idx, int max) {
    bool backed[MAX_STREAMS] = {0};
    bool any_player = false;
    int n = 0;

    for (int i = 0; i < d->n_streams; i++) {
        if (d->streams[i].base.id == 0)
            continue;
        backed[i] = daemon_stream_has_player(d->streams[i].name);
        any_player = any_player || backed[i];
    }
    for (int i = 0; i < d->n_streams && n < max; i++) {
        if (d->streams[i].base.id == 0 || (any_player && !backed[i]))
            continue;
        idx[n++] = i;
    }
    for (int i = 1; i < n; i++) {
        int v = idx[i];
        int j = i - 1;
        while (j >= 0 && strcmp(d->streams[idx[j]].name, d->streams[v].name) > 0) {
            idx[j + 1] = idx[j];
            j--;
        }
        idx[j + 1] = v;
    }
    return n;
}

static void daemon_advance_focus(PwDaemon *d, int dir, int exclude_idx) {
    int cand[MAX_STREAMS];
    int nc = daemon_focus_candidates(d, cand, MAX_STREAMS);
    int cur = -1;

    for (int k = 0; k < nc; k++)
        if (cand[k] == exclude_idx)
            cur = k;
    if (cur < 0) {
        d->focused_stream_id = nc > 0 ? d->streams[cand[0]].base.id : 0;
        return;
    }
    int next = cand[(cur + dir + nc) % nc];
    d->focused_stream_id = next == exclude_idx ? 0 : d->streams[next].base.id;
}

static char *daemon_focus_error(const char *msg) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "error");
    cJSON_AddBoolToObject(root, "reply", true);
    cJSON_AddStringToObject(root, "error", msg);
    char *line = json_line(root);
    cJSON_Delete(root);
    return line;
}

/* Handle cycle-next/cycle-prev (dir != 0) or focus by name (dir == 0).
 * Caller holds no locks. Returns a malloc'd reply line. */
static char *daemon_focus_request(PwDaemon *d, int dir, const char *name) {
    char target_name[256] = {0};
    bool found = false;

    pw_thread_loop_lock(d->loop);
    if (name) {
        int best = 0;
        int best_i = -1;
        for (int i = 0; i < d->n_streams; i++) {
            if (d->streams[i].base.id == 0)
                continue;
            int r1 = name_match_rank(d->streams[i].name, name);
            int r2 = name_match_rank(d->streams[i].node_name, name);
            int rank = r1 > r2 ? r1 : r2;
            if (rank > best) {
                best = rank;
                best_i = i;
            }
        }
        if (best_i >= 0) {
            d->focused_stream_id = d->streams[best_i].base.id;
            s_copy(target_name, sizeof(target_name), d->streams[best_i].name);
            found = true;
        }
    } else {
        int cand[MAX_STREAMS];
        int nc = daemon_focus_candidates(d, cand, MAX_STREAMS);
        char bus_focused[64] = {0};
        if (g_bus) {
            pthread_mutex_lock(&g_bus_lock);
            s_copy(bus_focused, sizeof(bus_focused), g_bus->focused_player);
            pthread_mutex_unlock(&g_bus_lock);
        }
        int fidx = daemon_focused_stream_index(d, bus_focused);
        int cur = -1;
        for (int k = 0; k < nc; k++)
            if (cand[k] == fidx)
                cur = k;
        if (nc > 0) {
            int tgt = cand[cur < 0 ? (dir > 0 ? 0 : nc - 1) : (cur + dir + nc) % nc];
            d->focused_stream_id = d->streams[tgt].base.id;
            s_copy(target_name, sizeof(target_name), d->streams[tgt].name);
            found = true;
        }
    }
    pw_thread_loop_unlock(d->loop);

    if (!found)
        return daemon_focus_error(name ? "no app stream matching name" : "no app streams");

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "stream");
    cJSON_AddStringToObject(root, "name", target_name);
    cJSON_AddStringToObject(root, "event", "focused");
    cJSON_AddBoolToObject(root, "reply", true);
    char *line = json_line(root);
    cJSON_Delete(root);
    return line;
}

static DaemonSink *daemon_default_sink(PwDaemon *d) {
    for (int i = 0; i < d->n_sinks; i++)
        if (d->sinks[i].base.id != 0 && strcmp(d->sinks[i].name, d->default_name) == 0)
            return &d->sinks[i];
    return NULL;
}

/* The focused stream: explicit focus, else the bus player's stream,
 * else the first player-backed stream, else the first stream. */
static int daemon_focused_stream_index(PwDaemon *d, const char *bus_focused_name) {
    if (d->focused_stream_id)
        for (int i = 0; i < d->n_streams; i++)
            if (d->streams[i].base.id == d->focused_stream_id)
                return i;
    if (bus_focused_name && bus_focused_name[0])
        for (int i = 0; i < d->n_streams; i++)
            if (d->streams[i].base.id != 0 && strcasecmp(d->streams[i].name, bus_focused_name) == 0)
                return i;
    for (int i = 0; i < d->n_streams; i++)
        if (d->streams[i].base.id != 0 && daemon_stream_has_player(d->streams[i].name))
            return i;
    for (int i = 0; i < d->n_streams; i++)
        if (d->streams[i].base.id != 0)
            return i;
    return -1;
}

static DaemonStream *daemon_resolve_stream(PwDaemon *d, const char *name) {
    if (!name || strcmp(name, "-") == 0) {
        char focused[64] = {0};
        if (g_bus) {
            pthread_mutex_lock(&g_bus_lock);
            s_copy(focused, sizeof(focused), g_bus->focused_player);
            pthread_mutex_unlock(&g_bus_lock);
        }
        int idx = daemon_focused_stream_index(d, focused);
        return idx >= 0 ? &d->streams[idx] : NULL;
    }
    int best = 0;
    DaemonStream *found = NULL;
    for (int i = 0; i < d->n_streams; i++) {
        if (d->streams[i].base.id == 0)
            continue;
        int r1 = name_match_rank(d->streams[i].name, name);
        int r2 = name_match_rank(d->streams[i].node_name, name);
        int rank = r1 > r2 ? r1 : r2;
        if (rank > best) {
            best = rank;
            found = &d->streams[i];
        }
    }
    return found;
}

static void daemon_set_node_volume(struct pw_node *node, uint32_t n_ch, float linear) {
    uint8_t buf[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    struct spa_pod *param;

    if (n_ch == 0) {
        param = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props,
                                           SPA_PROP_volume, SPA_POD_Float(linear));
    } else {
        float *vols = calloc(n_ch, sizeof(float));
        if (!vols)
            return;
        for (uint32_t i = 0; i < n_ch; i++)
            vols[i] = linear;
        param = spa_pod_builder_add_object(
            &b, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props, SPA_PROP_channelVolumes,
            SPA_POD_Array(sizeof(float), SPA_TYPE_Float, n_ch, vols));
        free(vols);
    }
    pw_node_set_param(node, SPA_PARAM_Props, 0, param);
}

static void daemon_set_node_mute(struct pw_node *node, bool mute) {
    uint8_t buf[256];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    struct spa_pod *param = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props,
                                                       SPA_PROP_mute, SPA_POD_Bool(mute));
    pw_node_set_param(node, SPA_PARAM_Props, 0, param);
}

static void daemon_set_sink_route(DaemonSink *sink, const float *vols, uint32_t n_ch, bool mute,
                                  bool set_vol, bool set_mute) {
    char buf[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    struct spa_pod_frame f[2];

    spa_pod_builder_push_object(&b, &f[0], SPA_TYPE_OBJECT_ParamRoute, SPA_PARAM_Route);
    spa_pod_builder_add(&b, SPA_PARAM_ROUTE_index, SPA_POD_Int(sink->route_index),
                        SPA_PARAM_ROUTE_device, SPA_POD_Int(sink->card_device), 0);

    spa_pod_builder_prop(&b, SPA_PARAM_ROUTE_props, 0);
    spa_pod_builder_push_object(&b, &f[1], SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
    if (set_vol && vols && n_ch > 0)
        spa_pod_builder_add(&b, SPA_PROP_channelVolumes,
                            SPA_POD_Array(sizeof(float), SPA_TYPE_Float, n_ch, vols), 0);
    if (set_mute)
        spa_pod_builder_add(&b, SPA_PROP_mute, SPA_POD_Bool(mute), 0);
    spa_pod_builder_pop(&b, &f[1]);

    spa_pod_builder_prop(&b, SPA_PARAM_ROUTE_save, 0);
    spa_pod_builder_bool(&b, true);

    struct spa_pod *param = spa_pod_builder_pop(&b, &f[0]);
    pw_device_set_param(sink->device, SPA_PARAM_Route, 0, param);
}

/* Send one sink volume change and mark it in flight;
 * the echo in on_node_param_daemon releases the next one. */
static void daemon_sink_send_volume(DaemonSink *sink, float level) {
    /* An unchanged level produces no echo, so sending it would leave
     * has_sent set until the tick rescues it. */
    if (fabsf(level - sink->base.level) < 0.01f)
        return;

    float linear = perceptual_to_linear(level);
    uint32_t n_ch = sink->base.n_channels;

    if (sink->device && sink->card_device >= 0 && sink->route_index >= 0) {
        float *vols = calloc(n_ch > 0 ? n_ch : 1, sizeof(float));
        if (!vols)
            return;
        for (uint32_t i = 0; i < n_ch; i++)
            vols[i] = linear;
        daemon_set_sink_route(sink, vols, n_ch, false, true, false);
        free(vols);
    } else if (sink->base.node) {
        daemon_set_node_volume(sink->base.node, n_ch, linear);
    } else {
        return;
    }
    sink->base.sent_level = level;
    sink->base.has_sent = true;
}

static char *daemon_apply_sink(PwDaemon *d, char *save) {
    const char *sub = strtok_r(NULL, " \t\r\n", &save);
    if (!sub)
        return daemon_focus_error("sink command needs a verb");

    pw_thread_loop_lock(d->loop);
    char *reply = NULL;
    if (strcmp(sub, "status") == 0) {
        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "type", "sink-list");
        cJSON_AddBoolToObject(root, "reply", true);
        cJSON *arr = cJSON_AddArrayToObject(root, "sinks");
        DaemonSink *def = daemon_default_sink(d);
        for (int i = 0; i < d->n_sinks; i++) {
            DaemonSink *sk = &d->sinks[i];
            if (sk->base.id == 0)
                continue;
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "name", sk->name);
            if (sk->nick[0])
                cJSON_AddStringToObject(item, "nick", sk->nick);
            cJSON_AddNumberToObject(item, "level", (double)sk->base.level);
            cJSON_AddBoolToObject(item, "muted", sk->base.muted);
            cJSON_AddStringToObject(item, "icon", volume_icon(sk->base.level, sk->base.muted));
            cJSON_AddBoolToObject(item, "default", sk == def);
            cJSON_AddItemToArray(arr, item);
        }
        reply = json_line(root);
        cJSON_Delete(root);
    } else if (strcmp(sub, "next") == 0 || strcmp(sub, "prev") == 0) {
        int dir = sub[0] == 'n' ? +1 : -1;
        int alive[MAX_SINKS];
        int na = 0;
        int cur = -1;
        for (int i = 0; i < d->n_sinks; i++) {
            if (d->sinks[i].base.id == 0)
                continue;
            if (d->sinks[i].name[0] && strcmp(d->sinks[i].name, d->default_name) == 0)
                cur = na;
            alive[na++] = i;
        }
        if (na == 0 || !d->metadata) {
            reply = daemon_focus_error(!d->metadata ? "no default metadata" : "no sinks available");
        } else {
            int pick = cur < 0 ? (dir > 0 ? 0 : na - 1) : (cur + dir + na) % na;
            const char *new_name = d->sinks[alive[pick]].name;
            cJSON *meta = cJSON_CreateObject();
            cJSON_AddStringToObject(meta, "name", new_name);
            char *value = cJSON_PrintUnformatted(meta);
            cJSON_Delete(meta);
            if (value) {
                pw_metadata_set_property(d->metadata, PW_ID_CORE, "default.audio.sink",
                                         "Spa:String:JSON", value);
                pw_metadata_set_property(d->metadata, PW_ID_CORE, "default.configured.audio.sink",
                                         "Spa:String:JSON", value);
                cJSON_free(value);
            }
            cJSON *root = cJSON_CreateObject();
            cJSON_AddStringToObject(root, "type", "sink-switch");
            cJSON_AddBoolToObject(root, "reply", true);
            cJSON_AddStringToObject(root, "name", new_name);
            reply = json_line(root);
            cJSON_Delete(root);
        }
    } else if (strcmp(sub, "set-default") == 0) {
        const char *arg = strtok_r(NULL, " \t\r\n", &save);
        if (!arg) {
            reply = daemon_focus_error("set-default needs a name");
        } else {
            int best = 0;
            const char *new_name = NULL;
            for (int i = 0; i < d->n_sinks; i++) {
                if (d->sinks[i].base.id == 0)
                    continue;
                int r1 = name_match_rank(d->sinks[i].name, arg);
                int r2 = name_match_rank(d->sinks[i].nick, arg);
                int rank = r1 > r2 ? r1 : r2;
                if (rank > best) {
                    best = rank;
                    new_name = d->sinks[i].name;
                }
            }
            if (!new_name || !d->metadata) {
                reply =
                    daemon_focus_error(!d->metadata ? "no default metadata" : "no matching sink");
            } else {
                cJSON *meta = cJSON_CreateObject();
                cJSON_AddStringToObject(meta, "name", new_name);
                char *value = cJSON_PrintUnformatted(meta);
                cJSON_Delete(meta);
                if (value) {
                    pw_metadata_set_property(d->metadata, PW_ID_CORE, "default.audio.sink",
                                             "Spa:String:JSON", value);
                    pw_metadata_set_property(d->metadata, PW_ID_CORE,
                                             "default.configured.audio.sink", "Spa:String:JSON",
                                             value);
                    cJSON_free(value);
                }
                cJSON *root = cJSON_CreateObject();
                cJSON_AddStringToObject(root, "type", "sink-switch");
                cJSON_AddBoolToObject(root, "reply", true);
                cJSON_AddStringToObject(root, "name", new_name);
                reply = json_line(root);
                cJSON_Delete(root);
            }
        }
    } else if (strcmp(sub, "vol-up") == 0 || strcmp(sub, "vol-down") == 0 ||
               strcmp(sub, "vol-set") == 0 || strcmp(sub, "mute") == 0) {
        DaemonSink *sk = daemon_default_sink(d);
        if (!sk) {
            reply = daemon_focus_error("no default sink");
        } else if (strcmp(sub, "mute") == 0) {
            bool new_mute = !sk->base.muted;
            if (sk->device && sk->card_device >= 0 && sk->route_index >= 0)
                daemon_set_sink_route(sk, NULL, 0, new_mute, false, true);
            else if (sk->base.node)
                daemon_set_node_mute(sk->base.node, new_mute);
            DaemonSink tmp = *sk;
            tmp.base.muted = new_mute;
            cJSON *root = sink_to_json(&tmp, true);
            cJSON_AddBoolToObject(root, "reply", true);
            reply = json_line(root);
            cJSON_Delete(root);
        } else {
            float new_level;
            bool ok = true;
            if (strcmp(sub, "vol-set") == 0) {
                const char *arg = strtok_r(NULL, " \t\r\n", &save);
                new_level = arg ? volume_parse_level(arg) : -1;
                if (new_level < 0) {
                    reply = daemon_focus_error("vol-set needs a level");
                    ok = false;
                }
            } else {
                int delta = sub[4] == 'u' ? +5 : -5;
                new_level = volume_step(
                    sk->base.has_desired ? sk->base.desired_level : sk->base.level, delta);
            }
            if (ok) {
                sk->base.desired_level = new_level;
                sk->base.has_desired = true;
                if (!sk->base.has_sent || strcmp(sub, "vol-set") == 0)
                    daemon_sink_send_volume(sk, new_level);
                DaemonSink tmp = *sk;
                tmp.base.level = new_level;
                cJSON *root = sink_to_json(&tmp, true);
                cJSON_AddBoolToObject(root, "reply", true);
                reply = json_line(root);
                cJSON_Delete(root);
            }
        }
    } else {
        reply = daemon_focus_error("unknown sink command");
    }
    pw_thread_loop_unlock(d->loop);
    return reply;
}

static char *daemon_apply_app(PwDaemon *d, const char *op, char *save) {
    const char *name = strtok_r(NULL, " \t\r\n", &save);
    const char *arg = strtok_r(NULL, " \t\r\n", &save);

    pw_thread_loop_lock(d->loop);
    DaemonStream *st = daemon_resolve_stream(d, name);
    if (!st) {
        pw_thread_loop_unlock(d->loop);
        return daemon_focus_error(name && strcmp(name, "-") != 0 ? "no app stream matching name"
                                                                 : "no focused app");
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "reply", true);
    char *reply = NULL;
    if (strcmp(op, "app-volume") == 0) {
        if (arg) {
            double target = strtod(arg, NULL);
            if (arg[0] == '+' || arg[0] == '-')
                target = (st->base.has_desired ? st->base.desired_level : st->base.level) + target;
            if (target > 1.0)
                target = 1.0;
            if (target < 0.0)
                target = 0.0;
            if (st->base.node)
                daemon_set_node_volume(st->base.node, st->base.n_channels,
                                       perceptual_to_linear((float)target));
            st->base.desired_level = (float)target;
            st->base.has_desired = true;
        }
        cJSON_AddStringToObject(root, "type", "app");
        cJSON_AddStringToObject(root, "name", st->name);
        cJSON_AddNumberToObject(root, "level",
                                (double)(arg ? st->base.desired_level : st->base.level));
        cJSON_AddBoolToObject(root, "muted", st->base.muted);
        cJSON_AddStringToObject(
            root, "icon",
            volume_icon(arg ? st->base.desired_level : st->base.level, st->base.muted));
    } else if (strcmp(op, "app-mute") == 0) {
        bool new_mute = !st->base.muted;
        if (arg && (strcmp(arg, "on") == 0 || strcmp(arg, "1") == 0))
            new_mute = true;
        else if (arg && (strcmp(arg, "off") == 0 || strcmp(arg, "0") == 0))
            new_mute = false;
        if (st->base.node)
            daemon_set_node_mute(st->base.node, new_mute);
        cJSON_AddStringToObject(root, "type", "app");
        cJSON_AddStringToObject(root, "name", st->name);
        cJSON_AddNumberToObject(root, "level", (double)st->base.level);
        cJSON_AddBoolToObject(root, "muted", new_mute);
        cJSON_AddStringToObject(root, "icon", volume_icon(st->base.level, new_mute));
    } else {
        int dir = 0;
        if (arg && strcmp(arg, "--next") == 0)
            dir = +1;
        else if (arg && strcmp(arg, "--prev") == 0)
            dir = -1;

        DaemonSink *sk = NULL;
        if (dir != 0) {
            uint32_t current = pw_link_map_target(&d->links, st->base.id);
            int cur = -1;
            int pick = -1;
            for (int i = 0; i < d->n_sinks; i++) {
                if (d->sinks[i].base.id == 0)
                    continue;
                if (d->sinks[i].base.id == current)
                    cur = i;
            }
            for (int step = 1; step <= d->n_sinks; step++) {
                int cand =
                    cur < 0 ? (dir > 0 ? 0 : d->n_sinks - 1) : (cur + dir * step) % d->n_sinks;
                if (cand < 0)
                    cand += d->n_sinks;
                if (d->sinks[cand].base.id != 0) {
                    pick = cand;
                    break;
                }
            }
            if (pick >= 0)
                sk = &d->sinks[pick];
        } else if (arg && strcmp(arg, "--default") == 0) {
            sk = daemon_default_sink(d);
        } else if (arg) {
            int best = 0;
            for (int i = 0; i < d->n_sinks; i++) {
                if (d->sinks[i].base.id == 0)
                    continue;
                int r1 = name_match_rank(d->sinks[i].name, arg);
                int r2 = name_match_rank(d->sinks[i].nick, arg);
                int rank = r1 > r2 ? r1 : r2;
                if (rank > best) {
                    best = rank;
                    sk = &d->sinks[i];
                }
            }
        }

        if (!sk || !d->metadata) {
            cJSON_Delete(root);
            pw_thread_loop_unlock(d->loop);
            return daemon_focus_error(!d->metadata ? "no default metadata" : "no matching sink");
        }
        char value[16];
        snprintf(value, sizeof(value), "%u", sk->base.id);
        pw_metadata_set_property(d->metadata, st->base.id, "target.object", "Spa:Id", value);
        cJSON_AddStringToObject(root, "type", "stream");
        cJSON_AddStringToObject(root, "name", st->name);
        cJSON_AddStringToObject(root, "event", "moved");
        cJSON_AddStringToObject(root, "sink", sk->nick[0] ? sk->nick : sk->name);
    }
    reply = json_line(root);
    cJSON_Delete(root);
    pw_thread_loop_unlock(d->loop);
    return reply;
}

static char *daemon_apply_request(PwDaemon *d, char *line) {
    char *save = NULL;
    char *op = strtok_r(line, " \t\r\n", &save);

    if (op && strcmp(op, "sink") == 0)
        return daemon_apply_sink(d, save);
    if (op && (strcmp(op, "app-volume") == 0 || strcmp(op, "app-mute") == 0 ||
               strcmp(op, "app-move") == 0))
        return daemon_apply_app(d, op, save);
    return NULL;
}

static cJSON *stopped_player_reply(void) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "player");
    cJSON_AddStringToObject(root, "name", "player");
    cJSON_AddStringToObject(root, "status", "Stopped");
    cJSON_AddBoolToObject(root, "reply", true);
    return root;
}

static char *daemon_player_request(PwDaemon *d, char *line) {
    char *save = NULL;
    MprisSelection sel = {0};
    const char *verb = NULL;
    char *vargs[16];
    int nvarg = 0;

    for (char *t = strtok_r(line, " \t\r\n", &save); t; t = strtok_r(NULL, " \t\r\n", &save)) {
        if (!verb) {
            if (strcmp(t, "--all-players") == 0)
                sel.all = true;
            else if (strncmp(t, "--player=", 9) == 0)
                sel.player = t + 9;
            else if (strcmp(t, "--player") == 0 && save && *save)
                sel.player = strtok_r(NULL, " \t\r\n", &save);
            else if (strncmp(t, "--ignore-player=", 16) == 0)
                sel.ignore = t + 16;
            else if (strcmp(t, "--ignore-player") == 0 && save && *save)
                sel.ignore = strtok_r(NULL, " \t\r\n", &save);
            else
                verb = t;
        } else if (nvarg < 16) {
            vargs[nvarg++] = t;
        }
    }
    if (!verb)
        return daemon_focus_error("player command needs a verb");

    MprisPlayer copies[MPRIS_MAX_PLAYERS];
    int n_copies = 0;
    char bus_focused[64] = {0};
    if (g_bus) {
        pthread_mutex_lock(&g_bus_lock);
        n_copies = g_bus->n_players;
        for (int i = 0; i < n_copies; i++)
            copies[i] = g_bus->players[i];
        s_copy(bus_focused, sizeof(bus_focused), g_bus->focused_player);
        pthread_mutex_unlock(&g_bus_lock);
    }

    char stream_name[256] = {0};
    pw_thread_loop_lock(d->loop);
    int fidx = daemon_focused_stream_index(d, bus_focused);
    if (fidx >= 0)
        s_copy(stream_name, sizeof(stream_name), d->streams[fidx].name);
    pw_thread_loop_unlock(d->loop);

    char focused_shortname[64] = {0};
    s_copy(focused_shortname, sizeof(focused_shortname), bus_focused);
    if (stream_name[0]) {
        for (int i = 0; i < n_copies; i++)
            if (strcasecmp(copies[i].shortname, stream_name) == 0) {
                s_copy(focused_shortname, sizeof(focused_shortname), copies[i].shortname);
                break;
            }
    }

    /* own connection: blocking calls must not disturb the daemon bus */
    sd_bus *bus = NULL;
    if (sd_bus_open_user(&bus) < 0)
        return daemon_focus_error("cannot connect to the session bus");

    cJSON *root = NULL;
    if (strcmp(verb, "list") == 0) {
        root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "type", "player-names");
        cJSON_AddBoolToObject(root, "reply", true);
        cJSON *arr = cJSON_AddArrayToObject(root, "players");
        for (int i = 0; i < n_copies; i++)
            cJSON_AddItemToArray(arr, cJSON_CreateString(copies[i].shortname));
    } else if (strcmp(verb, "status") == 0) {
        root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "type", "player-list");
        cJSON_AddBoolToObject(root, "reply", true);
        cJSON *arr = cJSON_AddArrayToObject(root, "players");
        for (int i = 0; i < n_copies; i++) {
            if (!mpris_selection_matches(&sel, copies[i].busname))
                continue;
            mpris_fetch_player_state(bus, &copies[i]);
            cJSON *item = cJSON_CreateObject();
            mpris_player_add_json(item, &copies[i]);
            cJSON_AddBoolToObject(item, "focused",
                                  strcasecmp(copies[i].shortname, focused_shortname) == 0);
            cJSON_AddItemToArray(arr, item);
        }
    } else {
        char targets[MPRIS_MAX_PLAYERS][128];
        int n = mpris_resolve_targets(copies, n_copies, &sel, focused_shortname, targets,
                                      MPRIS_MAX_PLAYERS);
        const char *arg = nvarg > 0 ? vargs[0] : NULL;

        if (strcmp(verb, "position") == 0) {
            if (n == 0) {
                root = stopped_player_reply();
            } else {
                sd_bus_message *preply = NULL;
                sd_bus_error err = SD_BUS_ERROR_NULL;
                int64_t pos_us = 0;
                int r = sd_bus_call_method(bus, targets[0], MPRIS_PATH, MPRIS_PROPS_IF, "Get", &err,
                                           &preply, "ss", MPRIS_PLAYER_IF, "Position");
                sd_bus_error_free(&err);
                if (r >= 0) {
                    sd_bus_message_read(preply, "v", "x", &pos_us);
                    sd_bus_message_unref(preply);
                }
                char pname[64];
                mpris_short_name(targets[0], pname, sizeof(pname));
                root = cJSON_CreateObject();
                cJSON_AddStringToObject(root, "type", "position");
                cJSON_AddBoolToObject(root, "reply", true);
                cJSON_AddStringToObject(root, "name", pname);
                cJSON_AddNumberToObject(root, "position", (double)pos_us / 1000000.0);
            }
        } else if (strcmp(verb, "metadata") == 0) {
            cJSON *arr = n > 1 ? cJSON_CreateArray() : NULL;
            for (int t = 0; t < n; t++) {
                cJSON *meta = mpris_fetch_metadata_json(bus, targets[t]);
                if (!meta)
                    meta = cJSON_CreateObject();
                if (nvarg > 0) {
                    cJSON *filtered = cJSON_CreateObject();
                    for (int i = 0; i < nvarg; i++) {
                        cJSON *item = mpris_metadata_item(meta, vargs[i]);
                        if (item)
                            cJSON_AddItemToObject(filtered, vargs[i], cJSON_Duplicate(item, true));
                    }
                    cJSON_Delete(meta);
                    meta = filtered;
                }
                char pname[64];
                mpris_short_name(targets[t], pname, sizeof(pname));
                cJSON *r = cJSON_CreateObject();
                cJSON_AddStringToObject(r, "type", "metadata");
                cJSON_AddBoolToObject(r, "reply", true);
                cJSON_AddStringToObject(r, "name", pname);
                cJSON_AddItemToObject(r, "metadata", meta);
                if (arr)
                    cJSON_AddItemToArray(arr, r);
                else
                    root = r;
            }
            if (arr)
                root = arr;
            if (!root) {
                root = stopped_player_reply();
            }
        } else {
            MprisCmd cmd;
            bool known = true;
            if (strcmp(verb, "play-pause") == 0)
                cmd = MPRIS_CMD_PLAY_PAUSE;
            else if (strcmp(verb, "play") == 0)
                cmd = MPRIS_CMD_PLAY;
            else if (strcmp(verb, "pause") == 0)
                cmd = MPRIS_CMD_PAUSE;
            else if (strcmp(verb, "stop") == 0)
                cmd = MPRIS_CMD_STOP;
            else if (strcmp(verb, "next") == 0)
                cmd = MPRIS_CMD_TRACK_NEXT;
            else if (strcmp(verb, "prev") == 0)
                cmd = MPRIS_CMD_TRACK_PREV;
            else if (strcmp(verb, "seek") == 0)
                cmd = MPRIS_CMD_SEEK;
            else if (strcmp(verb, "seek-abs") == 0)
                cmd = MPRIS_CMD_SEEK_ABS;
            else if (strcmp(verb, "vol-up") == 0)
                cmd = MPRIS_CMD_VOL_UP;
            else if (strcmp(verb, "vol-down") == 0)
                cmd = MPRIS_CMD_VOL_DOWN;
            else if (strcmp(verb, "volume") == 0)
                cmd = MPRIS_CMD_VOLUME;
            else if (strcmp(verb, "loop") == 0)
                cmd = MPRIS_CMD_LOOP;
            else if (strcmp(verb, "shuffle") == 0)
                cmd = MPRIS_CMD_SHUFFLE;
            else if (strcmp(verb, "open") == 0)
                cmd = MPRIS_CMD_OPEN;
            else
                known = false;

            if (!known) {
                sd_bus_unref(bus);
                return daemon_focus_error("unknown player command");
            }
            if (n == 0) {
                root = stopped_player_reply();
            } else {
                cJSON *arr = n > 1 ? cJSON_CreateArray() : NULL;
                for (int t = 0; t < n; t++) {
                    cJSON *r = mpris_apply_action(bus, targets[t], cmd, arg);
                    if (r)
                        cJSON_AddBoolToObject(r, "reply", true);
                    if (arr)
                        cJSON_AddItemToArray(arr, r);
                    else
                        root = r;
                }
                if (arr)
                    root = arr;
            }
        }
    }

    sd_bus_unref(bus);
    if (!root)
        return daemon_focus_error("player command failed");
    char *out = json_line(root);
    cJSON_Delete(root);
    return out;
}

static cJSON *build_snapshot(const char *changed) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "changed", changed ? changed : "");

    cJSON *sinks = cJSON_AddArrayToObject(root, "sinks");
    cJSON *default_sink = cJSON_AddObjectToObject(root, "default");
    cJSON *streams = cJSON_AddArrayToObject(root, "streams");
    char focused_stream_name[256] = {0};
    char focused_name[64] = {0};

    if (g_bus) {
        pthread_mutex_lock(&g_bus_lock);
        s_copy(focused_name, sizeof(focused_name), g_bus->focused_player);
        pthread_mutex_unlock(&g_bus_lock);
    }

    if (g_pw) {
        pw_thread_loop_lock(g_pw->loop);

        for (int i = 0; i < g_pw->n_sinks; i++) {
            DaemonSink *sk = &g_pw->sinks[i];
            if (sk->base.id == 0)
                continue;
            bool is_default = strcmp(sk->name, g_pw->default_name) == 0;
            cJSON_AddItemToArray(sinks, sink_to_json(sk, is_default));
            if (is_default) {
                cJSON_AddStringToObject(default_sink, "name", sk->name);
                cJSON_AddNumberToObject(default_sink, "level", sk->base.level);
                cJSON_AddBoolToObject(default_sink, "muted", sk->base.muted);
                cJSON_AddStringToObject(default_sink, "icon",
                                        volume_icon(sk->base.level, sk->base.muted));
            }
        }

        int focused_idx = daemon_focused_stream_index(g_pw, focused_name);
        if (focused_idx >= 0)
            s_copy(focused_stream_name, sizeof(focused_stream_name),
                   g_pw->streams[focused_idx].name);

        for (int i = 0; i < g_pw->n_streams; i++) {
            DaemonStream *st = &g_pw->streams[i];
            if (st->base.id == 0)
                continue;
            DaemonSink *target = stream_sink(g_pw, st->base.id);
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "name", st->name);
            cJSON_AddNumberToObject(item, "level", st->base.level);
            cJSON_AddBoolToObject(item, "muted", st->base.muted);
            cJSON_AddStringToObject(item, "icon", volume_icon(st->base.level, st->base.muted));
            cJSON_AddStringToObject(item, "sink", target ? target->name : "");
            cJSON_AddStringToObject(item, "sink-nick", target ? target->nick : "");
            bool is_focused = (i == focused_idx);
            cJSON_AddBoolToObject(item, "focused", is_focused);
            cJSON_AddItemToArray(streams, item);
        }

        pw_thread_loop_unlock(g_pw->loop);
    }

    pthread_mutex_lock(&g_bus_lock);
    cJSON *players = cJSON_AddArrayToObject(root, "players");
    cJSON *focused_json = cJSON_AddObjectToObject(root, "player");
    if (g_bus) {
        /* the cycled stream wins: its player is the focused player */
        const char *eff_name = g_bus->focused_player;
        MprisPlayer *eff = bus_find_by_name(g_bus, eff_name);
        if (focused_stream_name[0]) {
            for (int i = 0; i < g_bus->n_players; i++) {
                if (strcasecmp(g_bus->players[i].shortname, focused_stream_name) == 0) {
                    eff = &g_bus->players[i];
                    eff_name = eff->shortname;
                    break;
                }
            }
        }

        for (int i = 0; i < g_bus->n_players; i++) {
            MprisPlayer *p = &g_bus->players[i];
            cJSON *item = cJSON_CreateObject();
            mpris_player_add_json(item, p);
            cJSON_AddBoolToObject(item, "focused", strcmp(p->shortname, eff_name) == 0);
            cJSON_AddItemToArray(players, item);
        }
        cJSON_AddStringToObject(root, "focused-player", eff_name);

        if (eff)
            mpris_player_add_json(focused_json, eff);
    } else {
        cJSON_AddStringToObject(root, "focused-player", "");
    }
    pthread_mutex_unlock(&g_bus_lock);

    return root;
}

static bool has_snapshot_client(SockClient *clients, int n_clients) {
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

    pw_thread_loop_lock(g_pw->loop);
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
    pw_thread_loop_unlock(g_pw->loop);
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

    pthread_mutex_lock(&g_bus_lock);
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
    pthread_mutex_unlock(&g_bus_lock);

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
    pthread_mutex_lock(&g_bus_lock);
    MprisPlayer *focused = g_bus ? bus_find_by_busname(g_bus, busname) : NULL;
    if (focused) {
        focused->position = (double)pos_us / 1000000.0;
        found = true;
    }
    pthread_mutex_unlock(&g_bus_lock);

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

static void clients_epoll_update(int epfd, SockClient *clients, int n_clients) {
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
    int wakeup[2];
    if (pipe(wakeup) < 0) {
        log_err("pipe: %s", strerror(errno));
        return -1;
    }

    pw_init(NULL, NULL);

    /* Block signals so they arrive via signalfd (PW pattern). The PW thread
     * inherits this mask. SIGPIPE must be ignored to avoid process kill on
     * sock_broadcast write to a disconnected client. */
    sigset_t sigmask;
    sigemptyset(&sigmask);
    sigaddset(&sigmask, SIGINT);
    sigaddset(&sigmask, SIGTERM);
    sigaddset(&sigmask, SIGQUIT);
    sigprocmask(SIG_BLOCK, &sigmask, NULL);
    signal(SIGPIPE, SIG_IGN);

    PwDaemon pw = {0};
    g_pw = &pw;
    pw.wakeup_fd = wakeup[1];

    int sigfd = -1;
    int timer_fd = -1;
    int server_fd = -1;
    int epfd = -1;
    SockClient clients[MAX_CLIENTS];
    int n_clients = 0;
    int ret = -1;

    BusDaemon bus = {0};
    bus.wakeup_fd = wakeup[1];

    pw.loop = pw_thread_loop_new("nyq-pw", NULL);
    if (!pw.loop) {
        log_err("pw_thread_loop_new failed");
        goto err;
    }

    pw.ctx = pw_context_new(pw_thread_loop_get_loop(pw.loop), NULL, 0);
    if (!pw.ctx) {
        log_err("pw_context_new failed");
        goto err;
    }

    pw_thread_loop_lock(pw.loop);
    pw.core = pw_context_connect(pw.ctx, NULL, 0);
    if (!pw.core) {
        pw_thread_loop_unlock(pw.loop);
        log_err("pw_context_connect failed");
        goto err;
    }

    pw.registry = pw_core_get_registry(pw.core, PW_VERSION_REGISTRY, 0);
    if (!pw.registry) {
        pw_thread_loop_unlock(pw.loop);
        log_err("pw_core_get_registry failed");
        goto err;
    }
    pw_registry_add_listener(pw.registry, &pw.registry_listener, &registry_events_daemon, &pw);
    pw_thread_loop_unlock(pw.loop);

    /* D-Bus */
    pthread_mutex_lock(&g_bus_lock);
    g_bus = &bus;
    pthread_mutex_unlock(&g_bus_lock);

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

    /* Start the PipeWire thread only after the startup D-Bus round-trips,
     * so they cannot run while this thread holds g_bus_lock. */
    pw_thread_loop_start(pw.loop);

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

    struct epoll_event ev = {0};
    ev.events = EPOLLIN;
    ev.data.fd = wakeup[0];
    epoll_ctl(epfd, EPOLL_CTL_ADD, wakeup[0], &ev);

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
            continue;
        }

        for (int i = 0; i < n; i++) {
            int fd = events[i].data.fd;

            if (fd == wakeup[0]) {
                char buf[64];
                ssize_t nr = read(wakeup[0], buf, sizeof(buf));
                (void)nr;
                Event event;
                while (eq_pop(&event)) {
                    char *snap = NULL;
                    if (has_snapshot_client(clients, n_clients)) {
                        cJSON *root = build_snapshot(event.kind);
                        snap = json_line(root);
                        cJSON_Delete(root);
                    }
                    if (event.json)
                        sock_broadcast_delta(clients, &n_clients, event.json);
                    if (snap)
                        sock_broadcast_snapshot(clients, &n_clients, snap);
                    free(snap);
                    free(event.json);
                }
                clients_epoll_update(epfd, clients, n_clients);
                bus_flush_pending_fetches(&bus);

            } else if (fd == bus_fd) {
                while (sd_bus_process(bus.bus, NULL) > 0) {
                }
                bus_epoll_update(epfd, bus_fd, bus.bus);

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
                pw_thread_loop_lock(pw.loop);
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
                pw_thread_loop_unlock(pw.loop);

                pthread_mutex_lock(&g_bus_lock);
                for (int j = 0; j < bus.n_players && alive; j++)
                    alive = queue_client_json(&clients[ci], player_to_json(&bus.players[j]));
                pthread_mutex_unlock(&g_bus_lock);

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
    close(wakeup[0]);
    close(wakeup[1]);

    pthread_mutex_lock(&g_bus_lock);
    g_bus = NULL;
    pthread_mutex_unlock(&g_bus_lock);

    sd_bus_slot_unref(bus.props_slot);
    sd_bus_slot_unref(bus.name_slot);
    sd_bus_slot_unref(bus.switch_slot);
    sd_bus_unref(bus.bus);

    if (pw.loop) {
        pw_thread_loop_stop(pw.loop);
        pw_thread_loop_lock(pw.loop);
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
        pw_thread_loop_unlock(pw.loop);
        if (pw.ctx)
            pw_context_destroy(pw.ctx);
        pw_thread_loop_destroy(pw.loop);
    }
    pw_deinit();

    return ret;
}
