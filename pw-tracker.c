#include "daemon-internal.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include <pipewire/extensions/metadata.h>
#include <spa/param/props.h>
#include <spa/param/route.h>

#include <cJSON.h>

PwDaemon *g_pw = NULL;

DaemonPwClient *pw_find_client(PwDaemon *d, uint32_t id) {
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

    pw_copy_lowercase_name(src, stream->name, sizeof(stream->name));
    if (stream->name[0] == '\0')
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
float daemon_step_toward(float actual, float desired) {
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
                    emit_event_json(root);
                }
                s_copy(st->last_sink, sizeof(st->last_sink), sk->name);
            }
            emit_internal(KIND_LINK);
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
        emit_event_json(root);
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
            emit_event_json(root);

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
        emit_internal(KIND_LINK);
    }

    for (int i = 0; i < d->n_pw_clients; i++) {
        if (d->clients[i].id == id) {
            d->clients[i] = d->clients[--d->n_pw_clients];
            break;
        }
    }
}

const struct pw_registry_events registry_events_daemon = {
    PW_VERSION_REGISTRY_EVENTS,
    .global = on_global_daemon,
    .global_remove = on_global_remove_daemon,
};
