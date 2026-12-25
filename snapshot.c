#include "daemon-internal.h"
#include "util.h"

#include <string.h>

#include <cJSON.h>

void push_sink_switch_event(const char *name) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "sink-switch");
    cJSON_AddStringToObject(root, "kind", kind_name(KIND_DEFAULT_SINK));
    cJSON_AddStringToObject(root, "name", name);
    emit_event_json(root);
}

cJSON *sink_to_json(const DaemonSink *sink, bool is_default) {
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

void push_sink_event(const DaemonSink *sink, bool is_default, enum EventKind kind) {
    cJSON *root = sink_to_json(sink, is_default);
    cJSON_AddStringToObject(root, "kind", kind_name(kind));
    emit_event_json(root);
}

cJSON *stream_to_json(const DaemonStream *stream, const char *event) {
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

void push_stream_event(const DaemonStream *stream, enum EventKind kind) {
    const char *event = kind == KIND_STREAM_ADDED ? "added" : "removed";
    cJSON *root = stream_to_json(stream, event);
    cJSON_AddStringToObject(root, "kind", kind_name(kind));
    emit_event_json(root);
}

cJSON *build_snapshot(const char *changed) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "changed", changed ? changed : "");

    cJSON *sinks = cJSON_AddArrayToObject(root, "sinks");
    cJSON *default_sink = cJSON_AddObjectToObject(root, "default");
    cJSON *streams = cJSON_AddArrayToObject(root, "streams");
    char focused_stream_name[256] = {0};
    char focused_name[64] = {0};

    if (g_bus) {
        s_copy(focused_name, sizeof(focused_name), g_bus->focused_player);
    }

    if (g_pw) {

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
    }

    cJSON *players = cJSON_AddArrayToObject(root, "players");
    cJSON *focused_json = cJSON_AddObjectToObject(root, "player");
    if (g_bus) {
        /* the cycled stream wins: its player is the focused player */
        int eff_idx = effective_focused_index(g_bus->players, g_bus->n_players,
                                              g_bus->focused_player, focused_stream_name);
        MprisPlayer *eff = eff_idx >= 0 ? &g_bus->players[eff_idx] : NULL;
        const char *eff_name = eff ? eff->shortname : g_bus->focused_player;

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

    return root;
}
