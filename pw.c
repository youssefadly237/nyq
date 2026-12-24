#include "pw.h"
#include "util.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <pipewire/pipewire.h>
#include <pipewire/device.h>
#include <pipewire/extensions/metadata.h>
#include <spa/param/props.h>
#include <spa/param/route.h>
#include <spa/pod/parser.h>
#include <spa/pod/builder.h>
#include <spa/utils/result.h>

#include <cJSON.h>

/* Sink registry */

#define MAX_SINKS 32
#define MAX_STREAMS 64

/* Shared SPA pod parsing */

int pw_parse_route(const struct spa_pod *param, uint32_t *index, uint32_t *device,
                   uint32_t *direction) {
    if (!param)
        return -1;

    uint32_t idx = UINT32_MAX, dev = UINT32_MAX, dir = UINT32_MAX;
    spa_pod_parse_object(param, SPA_TYPE_OBJECT_ParamRoute, NULL, SPA_PARAM_ROUTE_index,
                         SPA_POD_OPT_Int(&idx), SPA_PARAM_ROUTE_device, SPA_POD_OPT_Int(&dev),
                         SPA_PARAM_ROUTE_direction, SPA_POD_OPT_Id(&dir));
    if (idx == UINT32_MAX || dev == UINT32_MAX)
        return -1;

    *index = idx;
    *device = dev;
    *direction = dir;
    return 0;
}

bool pw_link_map_add(PwLinkMap *map, uint32_t id, const struct spa_dict *props) {
    const char *out_str = props ? spa_dict_lookup(props, PW_KEY_LINK_OUTPUT_NODE) : NULL;
    const char *in_str = props ? spa_dict_lookup(props, PW_KEY_LINK_INPUT_NODE) : NULL;
    if (!out_str || !in_str)
        return false;

    int idx = -1;
    for (int i = 0; i < PW_MAX_LINKS; i++) {
        if (map->items[i].id == 0) {
            idx = i;
            break;
        }
    }
    if (idx < 0)
        return false;

    if (idx >= map->n_links)
        map->n_links = idx + 1;
    map->items[idx].id = id;
    map->items[idx].output_node = (uint32_t)strtoul(out_str, NULL, 10);
    map->items[idx].input_node = (uint32_t)strtoul(in_str, NULL, 10);
    return true;
}

bool pw_link_map_remove(PwLinkMap *map, uint32_t id) {
    for (int i = 0; i < map->n_links; i++) {
        if (map->items[i].id == id) {
            map->items[i].id = 0;
            return true;
        }
    }
    return false;
}

uint32_t pw_link_map_target(const PwLinkMap *map, uint32_t output_node) {
    for (int i = 0; i < map->n_links; i++)
        if (map->items[i].id != 0 && map->items[i].output_node == output_node)
            return map->items[i].input_node;
    return 0;
}

int pw_parse_volumes(const struct spa_pod *param, const float **vols, uint32_t *n_channels,
                     bool *muted) {
    if (!param)
        return -1;

    uint32_t n_vals = 0, val_size = 0, val_type = 0;
    const void *arr_body = NULL;
    bool m = muted ? *muted : false;

    spa_pod_parse_object(param, SPA_TYPE_OBJECT_Props, NULL, SPA_PROP_channelVolumes,
                         SPA_POD_OPT_Array(&val_size, &val_type, &n_vals, &arr_body), SPA_PROP_mute,
                         SPA_POD_OPT_Bool(&m));

    if (muted)
        *muted = m;
    if (!arr_body || val_type != SPA_TYPE_Float || n_vals == 0)
        return -1;

    if (vols)
        *vols = arr_body;
    if (n_channels)
        *n_channels = n_vals;
    return 0;
}

typedef struct {
    uint32_t id;
    uint32_t device_id;
    char name[256];
    char nick[256];
} SinkEntry;

typedef struct {
    uint32_t id;
    char name[128];
    char node_name[256];
} StreamEntry;

/* Arguments for the app commands */
typedef struct {
    const char *name;
    bool has_value;
    bool relative;
    double value;
    int mute;      /* -1 toggle */
    int direction; /* 0 = use sink */
    const char *sink;
} AppArgs;

/* State */

typedef enum {
    PHASE_WAIT_GLOBALS,     /* initial registry burst + metadata properties  */
    PHASE_WAIT_METADATA,    /* extra roundtrip to ensure metadata arrived    */
    PHASE_WAIT_BIND,        /* node + device bind roundtrip                  */
    PHASE_WAIT_ROUTES,      /* device Route enum roundtrip                   */
    PHASE_WAIT_PARAMS,      /* node Props enum                               */
    PHASE_WAIT_PARAMS_SINK, /* iterating through sinks for status            */
    PHASE_WAIT_CONFIRM,     /* set_param sent, waiting for the roundtrip     */
    PHASE_WAIT_MOVE,        /* metadata written, waiting for the roundtrip   */
    PHASE_DONE,
} Phase;

typedef enum {
    PW_CMD_STATUS,
    PW_CMD_VOL_UP,
    PW_CMD_VOL_DOWN,
    PW_CMD_MUTE,
    PW_CMD_SINK_NEXT,
    PW_CMD_SINK_PREV,
    PW_CMD_SINK_SET_DEFAULT,
    PW_CMD_VOL_SET,
    PW_CMD_APP_VOLUME,
    PW_CMD_APP_MUTE,
    PW_CMD_APP_MOVE,
} PwCmd;

typedef struct {
    struct pw_main_loop *loop;
    struct pw_context *ctx;
    struct pw_core *core;
    struct pw_registry *registry;

    struct spa_hook core_listener;
    struct spa_hook registry_listener;
    struct spa_hook metadata_listener;
    struct spa_hook node_listener;
    struct spa_hook device_listener;

    struct pw_metadata *metadata;
    struct pw_node *node;
    struct pw_device *device;

    SinkEntry sinks[MAX_SINKS];
    int n_sinks;

    StreamEntry streams[MAX_STREAMS];
    int n_streams;

    PwLinkMap links;

    /* app command arguments */
    char app_query[128];
    double app_value;
    bool app_relative;
    bool app_has_value;
    int app_mute;  /* -1 toggle, 0 off, 1 on */
    int direction; /* 0 = by name, +1/-1 = cycle */
    char move_sink[256];
    char move_stream_label[128];
    char move_sink_label[256];
    bool app_mode;
    void (*emit_done)(void *self);

    uint32_t target_id;        /* bound node (sink or app) */
    char target_name[256];     /* app command: matched stream name */
    char default_sink[256];    /* metadata default.audio.sink */
    char configured_sink[256]; /* metadata default.configured.audio.sink */

    /* per-sink volume/mute collected for status list */
    float sink_levels[MAX_SINKS];
    bool sink_muted[MAX_SINKS];
    int current_sink_idx;
    bool got_sink_param;

    /* props read from node */
    float level;
    bool muted;
    uint32_t n_channels;

    /* route info read from device */
    int route_index; /* -1 = unknown */
    int card_device; /* -1 = unknown */

    PwCmd cmd;
    int sync_seq;
    Phase phase;
    int error;
} PwState;

/* Forward declarations */

static void start_bind(PwState *s);
static void start_routes(PwState *s);
static void start_params(PwState *s);
static void start_next_sink(PwState *s);
static void finish(PwState *s);
static void finish_app(PwState *s);
static void select_app_target(PwState *s);
static void do_app_move(PwState *s);
static void app_name_normalize(const struct spa_dict *props, char *buf, size_t len);
static void emit_app(const char *name, float level, bool muted);

/* Core events */

static void on_core_done(void *data, uint32_t id, int seq) {
    PwState *s = data;
    if (id != PW_ID_CORE || seq != s->sync_seq)
        return;

    switch (s->phase) {
    case PHASE_WAIT_GLOBALS:
        if (s->cmd == PW_CMD_APP_MOVE) {
            do_app_move(s);
            break;
        }
        if (s->app_mode) {
            /* app commands need no metadata */
            select_app_target(s);
            if (s->error)
                break;
            s->phase = PHASE_WAIT_BIND;
            start_bind(s);
        } else {
            s->phase = PHASE_WAIT_METADATA;
            s->sync_seq = pw_core_sync(s->core, PW_ID_CORE, 0);
        }
        break;
    case PHASE_WAIT_METADATA:
        if (s->cmd == PW_CMD_APP_MOVE) {
            do_app_move(s);
        } else if (s->cmd == PW_CMD_STATUS) {
            s->current_sink_idx = 0;
            start_next_sink(s);
        } else {
            s->phase = PHASE_WAIT_BIND;
            start_bind(s);
        }
        break;
    case PHASE_WAIT_BIND:
        if (s->app_mode) {
            /* streams have no card route */
            s->phase = PHASE_WAIT_PARAMS;
            start_params(s);
        } else {
            s->phase = PHASE_WAIT_ROUTES;
            start_routes(s);
        }
        break;
    case PHASE_WAIT_ROUTES:
        s->phase = PHASE_WAIT_PARAMS;
        start_params(s);
        break;
    case PHASE_WAIT_PARAMS:
        finish(s);
        break;
    case PHASE_WAIT_CONFIRM:
        if (s->app_mode)
            emit_app(s->target_name, s->level, s->muted);
        else
            emit_sink(STDOUT_FILENO, s->level, s->muted);
        s->phase = PHASE_DONE;
        pw_main_loop_quit(s->loop);
        break;
    case PHASE_WAIT_MOVE:
        if (s->emit_done)
            s->emit_done(s);
        s->phase = PHASE_DONE;
        pw_main_loop_quit(s->loop);
        break;
    case PHASE_WAIT_PARAMS_SINK:
        /* on_node_param() already advanced the index if a Props param
         * arrived; otherwise record zeros so we still make progress. */
        if (!s->got_sink_param) {
            s->sink_levels[s->current_sink_idx] = 0;
            s->sink_muted[s->current_sink_idx] = false;
            s->current_sink_idx++;
        }
        start_next_sink(s);
        break;
    default:
        break;
    }
}

static void on_core_error(void *data, uint32_t id, int seq, int res, const char *message) {
    PwState *s = data;
    fprintf(stderr, "nyq: pipewire error id=%u seq=%d res=%d: %s\n", id, seq, res, message);
    s->error = res;
    pw_main_loop_quit(s->loop);
}

static const struct pw_core_events core_events = {
    PW_VERSION_CORE_EVENTS,
    .done = on_core_done,
    .error = on_core_error,
};

/* Metadata events */

static int on_metadata_property(void *data, uint32_t subject, const char *key, const char *type,
                                const char *value) {
    PwState *s = data;
    (void)type;
    if (subject != PW_ID_CORE || !key || !value)
        return 0;
    if (strcmp(key, "default.audio.sink") == 0)
        parse_name_json(value, s->default_sink, sizeof(s->default_sink));
    else if (strcmp(key, "default.configured.audio.sink") == 0)
        parse_name_json(value, s->configured_sink, sizeof(s->configured_sink));
    return 0;
}

static const struct pw_metadata_events metadata_events = {
    PW_VERSION_METADATA_EVENTS,
    .property = on_metadata_property,
};

/* Device param event - read Route index + card device */

static void on_device_param(void *data, int seq, uint32_t id, uint32_t index, uint32_t next,
                            const struct spa_pod *param) {
    PwState *s = data;
    (void)seq;
    (void)index;
    (void)next;
    if (id != SPA_PARAM_Route || !param)
        return;

    uint32_t route_idx = 0, route_device = 0, direction = UINT32_MAX;
    if (pw_parse_route(param, &route_idx, &route_device, &direction) == 0 &&
        direction == (uint32_t)SPA_DIRECTION_OUTPUT) {
        s->route_index = (int)route_idx;
        s->card_device = (int)route_device;
    }
}

static const struct pw_device_events device_events = {
    PW_VERSION_DEVICE_EVENTS,
    .param = on_device_param,
};

/* Node param event */

static void on_node_param(void *data, int seq, uint32_t id, uint32_t index, uint32_t next,
                          const struct spa_pod *param) {
    PwState *s = data;
    (void)seq;
    (void)index;
    (void)next;
    if (id != SPA_PARAM_Props || s->phase == PHASE_DONE || s->phase == PHASE_WAIT_CONFIRM)
        return;

    const float *vols = NULL;
    uint32_t n_channels = 0;
    bool muted = false;

    if (pw_parse_volumes(param, &vols, &n_channels, &muted) < 0)
        return;

    s->level = linear_to_perceptual(vols[0]);
    s->muted = muted;
    s->n_channels = n_channels;

    if (s->phase == PHASE_WAIT_PARAMS_SINK) {
        /* At most once per sink; the done event is the fallback. */
        if (!s->got_sink_param) {
            s->sink_levels[s->current_sink_idx] = s->level;
            s->sink_muted[s->current_sink_idx] = s->muted;
            s->current_sink_idx++;
            s->got_sink_param = true;
            s->sync_seq = pw_core_sync(s->core, PW_ID_CORE, 0);
        }
        return;
    }

    finish(s);
}

static const struct pw_node_events node_events = {
    PW_VERSION_NODE_EVENTS,
    .param = on_node_param,
};

/* Registry events */

static void on_global(void *data, uint32_t id, uint32_t permissions, const char *type,
                      uint32_t version, const struct spa_dict *props) {
    PwState *s = data;
    (void)permissions;
    (void)version;

    if (strcmp(type, PW_TYPE_INTERFACE_Link) == 0) {
        pw_link_map_add(&s->links, id, props);
        return;
    }

    if (strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0) {
        const char *name = spa_dict_lookup(props, PW_KEY_METADATA_NAME);
        if (name && strcmp(name, "default") == 0 && !s->metadata) {
            s->metadata = pw_registry_bind(s->registry, id, PW_TYPE_INTERFACE_Metadata,
                                           PW_VERSION_METADATA, 0);
            if (s->metadata)
                pw_metadata_add_listener(s->metadata, &s->metadata_listener, &metadata_events, s);
        }
        return;
    }

    if (strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
        const char *media_class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
        const char *node_name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
        if (!media_class || !node_name)
            return;

        if (strcmp(media_class, "Stream/Output/Audio") == 0) {
            if (s->app_mode && s->n_streams < MAX_STREAMS) {
                StreamEntry *e = &s->streams[s->n_streams++];
                e->id = id;
                snprintf(e->node_name, sizeof(e->node_name), "%s", node_name);
                app_name_normalize(props, e->name, sizeof(e->name));
            }
            return;
        }

        if (strcmp(media_class, "Audio/Sink") != 0)
            return;
        if (s->app_mode && s->cmd != PW_CMD_APP_MOVE)
            return;

        if (s->n_sinks < MAX_SINKS) {
            const char *dev_str = spa_dict_lookup(props, "device.id");
            SinkEntry *e = &s->sinks[s->n_sinks];
            e->id = id;
            e->device_id = dev_str ? (uint32_t)strtoul(dev_str, NULL, 10) : 0;
            snprintf(e->name, sizeof(e->name), "%s", node_name);
            const char *nick = spa_dict_lookup(props, PW_KEY_NODE_NICK);
            if (nick)
                snprintf(e->nick, sizeof(e->nick), "%s", nick);
            else
                e->nick[0] = '\0';
            s->n_sinks++;
        }
    }
}

static void on_global_remove(void *data, uint32_t id) {
    PwState *s = data;
    pw_link_map_remove(&s->links, id);
    for (int i = 0; i < s->n_sinks; i++) {
        if (s->sinks[i].id == id) {
            s->sinks[i] = s->sinks[--s->n_sinks];
            break;
        }
    }
    for (int i = 0; i < s->n_streams; i++) {
        if (s->streams[i].id == id) {
            s->streams[i] = s->streams[--s->n_streams];
            break;
        }
    }
    if (id == s->target_id) {
        fprintf(stderr, "nyq: target removed\n");
        s->error = -1;
        pw_main_loop_quit(s->loop);
    }
}

static const struct pw_registry_events registry_events = {
    PW_VERSION_REGISTRY_EVENTS,
    .global = on_global,
    .global_remove = on_global_remove,
};

/* Phase transitions */

/* The sink the session uses: the live default, else the configured one,
 * else the only sink. Never guesses among several. */
static const char *effective_sink(const PwState *s) {
    if (s->default_sink[0])
        return s->default_sink;
    if (s->configured_sink[0])
        return s->configured_sink;
    if (s->n_sinks == 1)
        return s->sinks[0].name;
    return NULL;
}

static void start_bind(PwState *s) {
    if (s->app_mode) {
        s->node =
            pw_registry_bind(s->registry, s->target_id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0);
        if (!s->node) {
            fprintf(stderr, "nyq: failed to bind app node\n");
            s->error = -1;
            pw_main_loop_quit(s->loop);
            return;
        }
        pw_node_add_listener(s->node, &s->node_listener, &node_events, s);
        s->sync_seq = pw_core_sync(s->core, PW_ID_CORE, 0);
        return;
    }

    if (!s->metadata) {
        fprintf(stderr, "nyq: no default metadata found\n");
        s->error = -1;
        pw_main_loop_quit(s->loop);
        return;
    }

    /* sink cycle commands don't need a node */
    if (s->cmd == PW_CMD_SINK_NEXT || s->cmd == PW_CMD_SINK_PREV) {
        finish(s);
        return;
    }

    const char *wanted = effective_sink(s);
    s->target_id = 0;
    for (int i = 0; wanted && i < s->n_sinks; i++) {
        if (strcmp(s->sinks[i].name, wanted) == 0) {
            s->target_id = s->sinks[i].id;
            break;
        }
    }

    if (s->target_id == 0) {
        fprintf(stderr, "nyq: no default sink (set one with wpctl set-default)\n");
        s->error = -1;
        pw_main_loop_quit(s->loop);
        return;
    }

    s->node =
        pw_registry_bind(s->registry, s->target_id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0);
    if (!s->node) {
        fprintf(stderr, "nyq: failed to bind sink node\n");
        s->error = -1;
        pw_main_loop_quit(s->loop);
        return;
    }
    pw_node_add_listener(s->node, &s->node_listener, &node_events, s);

    /* bind parent device if available */
    s->device = NULL;
    s->card_device = -1;
    s->route_index = -1;
    for (int i = 0; i < s->n_sinks; i++) {
        if (s->sinks[i].id == s->target_id && s->sinks[i].device_id > 0) {
            s->device = (struct pw_device *)pw_registry_bind(
                s->registry, s->sinks[i].device_id, PW_TYPE_INTERFACE_Device, PW_VERSION_DEVICE, 0);
            if (s->device)
                pw_device_add_listener(s->device, &s->device_listener, &device_events, s);
            break;
        }
    }

    s->sync_seq = pw_core_sync(s->core, PW_ID_CORE, 0);
}

static void start_routes(PwState *s) {
    if (s->device) {
        pw_device_enum_params(s->device, 0, SPA_PARAM_Route, 0, -1, NULL);
    }
    s->sync_seq = pw_core_sync(s->core, PW_ID_CORE, 0);
}

static void start_params(PwState *s) {
    uint32_t ids[] = {SPA_PARAM_Props};
    pw_node_subscribe_params(s->node, ids, 1);
    pw_node_enum_params(s->node, 0, SPA_PARAM_Props, 0, 1, NULL);
    s->sync_seq = pw_core_sync(s->core, PW_ID_CORE, 0);
}

/* Sink cycling */

static void sink_apply_default(PwState *s, const char *new_name)
{
    cJSON *meta = cJSON_CreateObject();
    cJSON_AddStringToObject(meta, "name", new_name);
    char *value = cJSON_PrintUnformatted(meta);
    cJSON_Delete(meta);
    if (value) {
        pw_metadata_set_property(s->metadata, PW_ID_CORE, "default.audio.sink", "Spa:String:JSON",
                                 value);
        pw_metadata_set_property(s->metadata, PW_ID_CORE, "default.configured.audio.sink",
                                 "Spa:String:JSON", value);
        cJSON_free(value);
    }

    s_copy(s->move_sink_label, sizeof(s->move_sink_label), new_name);
    s->phase = PHASE_WAIT_MOVE;
    s->sync_seq = pw_core_sync(s->core, PW_ID_CORE, 0);
}

static void do_sink_cycle(PwState *s, int dir) {
    const char *wanted = effective_sink(s);
    if (s->n_sinks == 0) {
        fprintf(stderr, "nyq: no sinks available\n");
        s->error = -1;
        pw_main_loop_quit(s->loop);
        return;
    }

    int cur = -1;
    for (int i = 0; wanted && i < s->n_sinks; i++) {
        if (strcmp(s->sinks[i].name, wanted) == 0) {
            cur = i;
            break;
        }
    }

    int next = cur < 0 ? (dir > 0 ? 0 : s->n_sinks - 1) : (cur + dir + s->n_sinks) % s->n_sinks;
    sink_apply_default(s, s->sinks[next].name);
}

static void do_sink_set_default(PwState *s)
{
    int best = 0;
    const char *pick = NULL;
    for (int i = 0; i < s->n_sinks; i++) {
        int r1 = name_match_rank(s->sinks[i].name, s->move_sink);
        int r2 = name_match_rank(s->sinks[i].nick, s->move_sink);
        int rank = r1 > r2 ? r1 : r2;
        if (rank > best) {
            best = rank;
            pick = s->sinks[i].name;
        }
    }
    if (!pick) {
        fprintf(stderr, "nyq: no sink matching '%s'\n", s->move_sink);
        s->error = -1;
        pw_main_loop_quit(s->loop);
        return;
    }
    sink_apply_default(s, pick);
}

/* Route set helper - mirrors pulse-server exactly */

static void set_via_route(PwState *s, const float *vols, uint32_t n_ch, bool mute, bool set_vol,
                          bool set_mute) {
    char buf[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    struct spa_pod_frame f[2];

    spa_pod_builder_push_object(&b, &f[0], SPA_TYPE_OBJECT_ParamRoute, SPA_PARAM_Route);
    spa_pod_builder_add(&b, SPA_PARAM_ROUTE_index, SPA_POD_Int(s->route_index),
                        SPA_PARAM_ROUTE_device, SPA_POD_Int(s->card_device), 0);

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
    pw_device_set_param(s->device, SPA_PARAM_Route, 0, param);
}

/* Iterate through sinks collecting volume/mute for status */

static void start_next_sink(PwState *s) {
    const char *wanted = effective_sink(s);
    if (s->current_sink_idx >= s->n_sinks) {
        cJSON *arr = cJSON_CreateArray();
        for (int i = 0; i < s->n_sinks; i++) {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "name", s->sinks[i].name);
            if (s->sinks[i].nick[0])
                cJSON_AddStringToObject(item, "nick", s->sinks[i].nick);
            cJSON_AddNumberToObject(item, "level", (double)s->sink_levels[i]);
            cJSON_AddBoolToObject(item, "muted", s->sink_muted[i]);
            cJSON_AddStringToObject(item, "icon", volume_icon(s->sink_levels[i], s->sink_muted[i]));
            cJSON_AddBoolToObject(item, "default", wanted && strcmp(s->sinks[i].name, wanted) == 0);
            cJSON_AddItemToArray(arr, item);
        }
        emit_sink_list(STDOUT_FILENO, arr);
        s->phase = PHASE_DONE;
        pw_main_loop_quit(s->loop);
        return;
    }

    if (s->node) {
        spa_hook_remove(&s->node_listener);
        pw_proxy_destroy((struct pw_proxy *)s->node);
        s->node = NULL;
    }
    if (s->device) {
        spa_hook_remove(&s->device_listener);
        pw_proxy_destroy((struct pw_proxy *)s->device);
        s->device = NULL;
    }

    uint32_t id = s->sinks[s->current_sink_idx].id;
    s->node = pw_registry_bind(s->registry, id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0);
    if (!s->node) {
        fprintf(stderr, "nyq: failed to bind sink node\n");
        s->error = -1;
        pw_main_loop_quit(s->loop);
        return;
    }
    pw_node_add_listener(s->node, &s->node_listener, &node_events, s);

    s->level = 0;
    s->muted = false;
    s->n_channels = 0;
    s->route_index = -1;
    s->card_device = -1;

    if (s->sinks[s->current_sink_idx].device_id > 0) {
        s->device = (struct pw_device *)pw_registry_bind(
            s->registry, s->sinks[s->current_sink_idx].device_id, PW_TYPE_INTERFACE_Device,
            PW_VERSION_DEVICE, 0);
        if (s->device)
            pw_device_add_listener(s->device, &s->device_listener, &device_events, s);
    }

    s->phase = PHASE_WAIT_PARAMS_SINK;
    s->got_sink_param = false;
    uint32_t ids[] = {SPA_PARAM_Props};
    pw_node_subscribe_params(s->node, ids, 1);
    pw_node_enum_params(s->node, 0, SPA_PARAM_Props, 0, 1, NULL);
    s->sync_seq = pw_core_sync(s->core, PW_ID_CORE, 0);
}

/* Finish */

static void finish(PwState *s) {
    if (s->app_mode) {
        finish_app(s);
        return;
    }
    if (s->cmd == PW_CMD_SINK_NEXT) {
        do_sink_cycle(s, +1);
        return;
    }
    if (s->cmd == PW_CMD_SINK_PREV) {
        do_sink_cycle(s, -1);
        return;
    }
    if (s->cmd == PW_CMD_SINK_SET_DEFAULT) {
        do_sink_set_default(s);
        return;
    }

    bool via_route = (s->device != NULL && s->card_device >= 0 && s->route_index >= 0);

    if (s->cmd == PW_CMD_VOL_UP || s->cmd == PW_CMD_VOL_DOWN || s->cmd == PW_CMD_VOL_SET) {
        float new_level;
        if (s->cmd == PW_CMD_VOL_SET) {
            new_level = (float)s->app_value;
            if (new_level > 1.0f)
                new_level = 1.0f;
            if (new_level < 0.0f)
                new_level = 0.0f;
        } else {
            int delta = (s->cmd == PW_CMD_VOL_UP) ? +5 : -5;
            new_level = volume_step(s->level, delta);
        }
        float new_linear = perceptual_to_linear(new_level);

        /* Channel count comes from the server. */
        uint32_t n_ch = s->n_channels;
        float *vols = calloc(n_ch > 0 ? n_ch : 1, sizeof(float));
        if (!vols) {
            fprintf(stderr, "nyq: out of memory\n");
            s->error = -1;
            pw_main_loop_quit(s->loop);
            return;
        }
        for (uint32_t i = 0; i < n_ch; i++)
            vols[i] = new_linear;

        if (via_route) {
            set_via_route(s, vols, n_ch, false, true, false);
        } else {
            uint8_t buf[1024];
            struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
            struct spa_pod *param = spa_pod_builder_add_object(
                &b, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props, SPA_PROP_channelVolumes,
                SPA_POD_Array(sizeof(float), SPA_TYPE_Float, n_ch, vols));
            pw_node_set_param(s->node, SPA_PARAM_Props, 0, param);
        }
        free(vols);
        s->level = new_level;

    } else if (s->cmd == PW_CMD_MUTE) {
        bool new_mute = !s->muted;
        if (via_route) {
            set_via_route(s, NULL, 0, new_mute, false, true);
        } else {
            uint8_t buf[256];
            struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
            struct spa_pod *param = spa_pod_builder_add_object(
                &b, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props, SPA_PROP_mute, SPA_POD_Bool(new_mute));
            pw_node_set_param(s->node, SPA_PARAM_Props, 0, param);
        }
        s->muted = new_mute;
    }

    /* print only once the server has applied it (or the roundtrip ends) */
    s->phase = PHASE_WAIT_CONFIRM;
    s->sync_seq = pw_core_sync(s->core, PW_ID_CORE, 0);
}

/* App (stream) helpers */

static void app_name_normalize(const struct spa_dict *props, char *buf, size_t len) {
    const char *src = NULL;
    const char *v;

    if (!src && (v = spa_dict_lookup(props, PW_KEY_APP_NAME)) && v[0])
        src = v;
    if (!src && (v = spa_dict_lookup(props, PW_KEY_APP_PROCESS_BINARY)) && v[0])
        src = v;
    if (!src && (v = spa_dict_lookup(props, PW_KEY_APP_ID)) && v[0])
        src = v;
    if (!src && (v = spa_dict_lookup(props, PW_KEY_MEDIA_NAME)) && v[0])
        src = v;
    if (!src)
        src = spa_dict_lookup(props, PW_KEY_NODE_NAME);
    if (!src)
        src = "";

    size_t i = 0;
    for (; src[i] && i + 1 < len; i++)
        buf[i] = (char)tolower((unsigned char)src[i]);
    buf[i] = '\0';
}

/* Best-matching stream index for s->app_query, or -1. */
static int match_stream_index(PwState *s) {
    int best = 0;
    int match = -1;

    for (int i = 0; i < s->n_streams; i++) {
        int r1 = name_match_rank(s->streams[i].name, s->app_query);
        int r2 = name_match_rank(s->streams[i].node_name, s->app_query);
        int rank = r1 > r2 ? r1 : r2;
        if (rank > best) {
            best = rank;
            match = i;
            if (rank == 3)
                break;
        }
    }
    return match;
}

static void select_app_target(PwState *s) {
    int i = match_stream_index(s);
    if (i < 0) {
        fprintf(stderr, "nyq: no app stream matching '%s'\n", s->app_query);
        s->error = -1;
        pw_main_loop_quit(s->loop);
        return;
    }
    s->target_id = s->streams[i].id;
    s_copy(s->target_name, sizeof(s->target_name), s->streams[i].name);
}

static void emit_move(void *self) {
    PwState *s = self;

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "stream");
    cJSON_AddStringToObject(root, "name", s->move_stream_label);
    cJSON_AddStringToObject(root, "event", "moved");
    cJSON_AddStringToObject(root, "sink", s->move_sink_label);
    emit_json(STDOUT_FILENO, root);
    cJSON_Delete(root);
}

static void emit_sink_switch(void *self) {
    PwState *s = self;

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "sink-switch");
    cJSON_AddStringToObject(root, "name", s->move_sink_label);
    emit_json(STDOUT_FILENO, root);
    cJSON_Delete(root);
}

static void do_app_move(PwState *s) {
    int si = match_stream_index(s);
    uint32_t stream_id = si < 0 ? 0 : s->streams[si].id;
    const char *stream_label = si < 0 ? "" : s->streams[si].name;

    int sink_best = 0;
    uint32_t sink_id = 0;
    const char *sink_label = "";

    if ((s->direction == 1 || s->direction == -1) && s->n_sinks > 0) {
        /* base the cycle on the sink the stream is currently linked to */
        uint32_t current = pw_link_map_target(&s->links, stream_id);
        int cur = -1;
        for (int j = 0; current != 0 && j < s->n_sinks; j++)
            if (s->sinks[j].id == current)
                cur = j;
        int pick = cur < 0 ? 0 : (cur + s->direction + s->n_sinks) % s->n_sinks;
        sink_id = s->sinks[pick].id;
        sink_label = s->sinks[pick].nick[0] ? s->sinks[pick].nick : s->sinks[pick].name;
        sink_best = 3;
    } else {
        if (s->direction == 2) {
            const char *def = effective_sink(s);
            if (!def && s->phase != PHASE_WAIT_METADATA) {
                /* metadata snapshot has not landed yet; retry after it */
                s->phase = PHASE_WAIT_METADATA;
                s->sync_seq = pw_core_sync(s->core, PW_ID_CORE, 0);
                return;
            }
            if (def)
                s_copy(s->move_sink, sizeof(s->move_sink), def);
        }
        for (int i = 0; i < s->n_sinks; i++) {
            int r1 = name_match_rank(s->sinks[i].name, s->move_sink);
            int r2 = name_match_rank(s->sinks[i].nick, s->move_sink);
            int rank = r1 > r2 ? r1 : r2;
            if (rank > sink_best) {
                sink_best = rank;
                sink_id = s->sinks[i].id;
                sink_label = s->sinks[i].nick[0] ? s->sinks[i].nick : s->sinks[i].name;
            }
        }
    }

    if (stream_id == 0 || sink_id == 0 || !s->metadata) {
        fprintf(stderr, "nyq: %s\n",
                stream_id == 0 ? "no matching app stream"
                : sink_id == 0 ? "no matching sink"
                               : "no default metadata");
        s->error = -1;
        pw_main_loop_quit(s->loop);
        return;
    }

    char value[16];
    snprintf(value, sizeof(value), "%u", sink_id);
    int r = pw_metadata_set_property(s->metadata, stream_id, "target.object", "Spa:Id", value);
    if (r < 0) {
        fprintf(stderr, "nyq: failed to move stream: %d\n", r);
        s->error = -1;
        pw_main_loop_quit(s->loop);
        return;
    }

    s_copy(s->move_stream_label, sizeof(s->move_stream_label), stream_label);
    s_copy(s->move_sink_label, sizeof(s->move_sink_label), sink_label);
    s->phase = PHASE_WAIT_MOVE;
    s->sync_seq = pw_core_sync(s->core, PW_ID_CORE, 0);
}

static void emit_app(const char *name, float level, bool muted) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "app");
    cJSON_AddStringToObject(root, "name", name ? name : "");
    cJSON_AddNumberToObject(root, "level", (double)level);
    cJSON_AddBoolToObject(root, "muted", muted);
    cJSON_AddStringToObject(root, "icon", volume_icon(level, muted));
    emit_json(STDOUT_FILENO, root);
    cJSON_Delete(root);
}

static void finish_app(PwState *s) {
    if (s->cmd == PW_CMD_APP_VOLUME && !s->app_has_value) {
        emit_app(s->target_name, s->level, s->muted);
        s->phase = PHASE_DONE;
        pw_main_loop_quit(s->loop);
        return;
    }

    uint8_t buf[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    struct spa_pod *param;

    if (s->cmd == PW_CMD_APP_VOLUME) {
        double target = s->app_relative ? s->level + s->app_value : s->app_value;
        if (target > 1.0)
            target = 1.0;
        if (target < 0.0)
            target = 0.0;
        float linear = perceptual_to_linear((float)target);

        uint32_t n_ch = s->n_channels;
        if (n_ch == 0) {
            param = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props,
                                               SPA_PROP_volume, SPA_POD_Float(linear));
        } else {
            float *vols = calloc(n_ch, sizeof(float));
            if (!vols) {
                fprintf(stderr, "nyq: out of memory\n");
                s->error = -1;
                pw_main_loop_quit(s->loop);
                return;
            }
            for (uint32_t i = 0; i < n_ch; i++)
                vols[i] = linear;
            param = spa_pod_builder_add_object(
                &b, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props, SPA_PROP_channelVolumes,
                SPA_POD_Array(sizeof(float), SPA_TYPE_Float, n_ch, vols));
            free(vols);
        }
        s->level = (float)target;
    } else {
        bool new_mute = s->app_mute < 0 ? !s->muted : s->app_mute != 0;
        param = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props,
                                           SPA_PROP_mute, SPA_POD_Bool(new_mute));
        s->muted = new_mute;
    }

    pw_node_set_param(s->node, SPA_PARAM_Props, 0, param);
    s->phase = PHASE_WAIT_CONFIRM;
    s->sync_seq = pw_core_sync(s->core, PW_ID_CORE, 0);
}

/* Entry point */

static int pw_run(PwCmd cmd, const AppArgs *app) {
    PwState s = {0};
    s.cmd = cmd;
    s.card_device = -1;
    s.route_index = -1;
    s.app_mode = cmd == PW_CMD_APP_VOLUME || cmd == PW_CMD_APP_MUTE || cmd == PW_CMD_APP_MOVE ;
    s.app_mute = -1;

    if (app) {
        if (app->name)
            s_copy(s.app_query, sizeof(s.app_query), app->name);
        s.app_has_value = app->has_value;
        s.app_relative = app->relative;
        s.app_value = app->value;
        s.app_mute = app->mute;
        s.direction = app->direction;
        if (app->sink)
            s_copy(s.move_sink, sizeof(s.move_sink), app->sink);
    }

    if (cmd == PW_CMD_APP_MOVE)
        s.emit_done = emit_move;
    else if (cmd == PW_CMD_SINK_NEXT || cmd == PW_CMD_SINK_PREV ||
             cmd == PW_CMD_SINK_SET_DEFAULT)
        s.emit_done = emit_sink_switch;

    pw_init(NULL, NULL);

    s.loop = pw_main_loop_new(NULL);
    if (!s.loop) {
        fprintf(stderr, "nyq: pw_main_loop_new failed\n");
        goto cleanup;
    }

    s.ctx = pw_context_new(pw_main_loop_get_loop(s.loop), NULL, 0);
    if (!s.ctx) {
        fprintf(stderr, "nyq: pw_context_new failed\n");
        goto cleanup;
    }

    s.core = pw_context_connect(s.ctx, NULL, 0);
    if (!s.core) {
        fprintf(stderr, "nyq: pw_context_connect failed\n");
        goto cleanup;
    }

    s.registry = pw_core_get_registry(s.core, PW_VERSION_REGISTRY, 0);
    pw_core_add_listener(s.core, &s.core_listener, &core_events, &s);
    pw_registry_add_listener(s.registry, &s.registry_listener, &registry_events, &s);

    s.phase = PHASE_WAIT_GLOBALS;
    s.sync_seq = pw_core_sync(s.core, PW_ID_CORE, 0);

    pw_main_loop_run(s.loop);

cleanup:
    if (s.node) {
        spa_hook_remove(&s.node_listener);
        pw_proxy_destroy((struct pw_proxy *)s.node);
    }
    if (s.device) {
        spa_hook_remove(&s.device_listener);
        pw_proxy_destroy((struct pw_proxy *)s.device);
    }
    if (s.metadata) {
        spa_hook_remove(&s.metadata_listener);
        pw_proxy_destroy((struct pw_proxy *)s.metadata);
    }
    if (s.registry) {
        spa_hook_remove(&s.registry_listener);
        pw_proxy_destroy((struct pw_proxy *)s.registry);
    }
    if (s.core)
        pw_core_disconnect(s.core);
    if (s.ctx)
        pw_context_destroy(s.ctx);
    if (s.loop)
        pw_main_loop_destroy(s.loop);
    pw_deinit();

    return s.error;
}

/* Public API */

int pw_oneshot_status(void) {
    return pw_run(PW_CMD_STATUS, NULL);
}
int pw_oneshot_vol_up(void) {
    return pw_run(PW_CMD_VOL_UP, NULL);
}
int pw_oneshot_vol_down(void) {
    return pw_run(PW_CMD_VOL_DOWN, NULL);
}
int pw_oneshot_mute(void) {
    return pw_run(PW_CMD_MUTE, NULL);
}
int pw_oneshot_sink_next(void) {
    return pw_run(PW_CMD_SINK_NEXT, NULL);
}
int pw_oneshot_sink_prev(void) {
    return pw_run(PW_CMD_SINK_PREV, NULL);
}
int pw_oneshot_sink_set_default(const char *name) {
    AppArgs app = {.sink = name};
    return pw_run(PW_CMD_SINK_SET_DEFAULT, &app);
}
int pw_oneshot_vol_set(float level) {
    AppArgs app = {.value = level};
    return pw_run(PW_CMD_VOL_SET, &app);
}
int pw_app_volume(const char *name, bool has_value, bool relative, double value) {
    AppArgs app = {.name = name, .has_value = has_value, .relative = relative, .value = value};
    return pw_run(PW_CMD_APP_VOLUME, &app);
}
int pw_app_mute(const char *name, int mode) {
    AppArgs app = {.name = name, .mute = mode};
    return pw_run(PW_CMD_APP_MUTE, &app);
}
int pw_app_move(const char *name, int direction, const char *sink) {
    AppArgs app = {.name = name, .direction = direction, .sink = sink};
    return pw_run(PW_CMD_APP_MOVE, &app);
}
