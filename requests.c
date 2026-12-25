#include "daemon-internal.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <math.h>

#include <pipewire/extensions/metadata.h>

#include <systemd/sd-bus.h>

#include <cJSON.h>

/* Combined state for `listen --snapshot` consumers. */
DaemonSink *stream_sink(PwDaemon *d, uint32_t stream_node) {
    uint32_t target = pw_link_map_target(&d->links, stream_node);
    for (int j = 0; target != 0 && j < d->n_sinks; j++)
        if (d->sinks[j].base.id == target)
            return &d->sinks[j];
    return NULL;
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

void daemon_advance_focus(PwDaemon *d, int dir, int exclude_idx) {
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
char *daemon_focus_request(PwDaemon *d, int dir, const char *name) {
    char target_name[256] = {0};
    bool found = false;

    pw_loop_lock(d->loop);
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
            s_copy(bus_focused, sizeof(bus_focused), g_bus->focused_player);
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
    pw_loop_unlock(d->loop);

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
int daemon_focused_stream_index(PwDaemon *d, const char *bus_focused_name) {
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
            s_copy(focused, sizeof(focused), g_bus->focused_player);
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

/* Send one sink volume change and mark it in flight;
 * the echo in on_node_param_daemon releases the next one. */
void daemon_sink_send_volume(DaemonSink *sink, float level) {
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
        pw_set_route(sink->device, sink->route_index, sink->card_device, vols, n_ch, false, true,
                     false);
        free(vols);
    } else if (sink->base.node) {
        pw_set_node_volume(sink->base.node, n_ch, linear);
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

    pw_loop_lock(d->loop);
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
                pw_set_route(sk->device, sk->route_index, sk->card_device, NULL, 0, new_mute, false,
                             true);
            else if (sk->base.node)
                pw_set_node_mute(sk->base.node, new_mute);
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
    pw_loop_unlock(d->loop);
    return reply;
}

static char *daemon_apply_app(PwDaemon *d, const char *op, char *save) {
    const char *name = strtok_r(NULL, " \t\r\n", &save);
    const char *arg = strtok_r(NULL, " \t\r\n", &save);

    pw_loop_lock(d->loop);
    DaemonStream *st = daemon_resolve_stream(d, name);
    if (!st) {
        pw_loop_unlock(d->loop);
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
                pw_set_node_volume(st->base.node, st->base.n_channels,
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
            pw_set_node_mute(st->base.node, new_mute);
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
            pw_loop_unlock(d->loop);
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
    pw_loop_unlock(d->loop);
    return reply;
}

char *daemon_apply_request(PwDaemon *d, char *line) {
    char *save = NULL;
    char *op = strtok_r(line, " \t\r\n", &save);

    if (op && strcmp(op, "sink") == 0)
        return daemon_apply_sink(d, save);
    if (op && (strcmp(op, "app-volume") == 0 || strcmp(op, "app-mute") == 0 ||
               strcmp(op, "app-move") == 0))
        return daemon_apply_app(d, op, save);
    return NULL;
}

/* The effective focused player: the cycled stream's player wins over
 * the bus-focused player. Returns an index into players, or -1. */
int effective_focused_index(const MprisPlayer *players, int n, const char *bus_focused,
                            const char *stream_name) {
    if (stream_name && stream_name[0])
        for (int i = 0; i < n; i++)
            if (strcasecmp(players[i].shortname, stream_name) == 0)
                return i;
    if (bus_focused && bus_focused[0])
        for (int i = 0; i < n; i++)
            if (strcasecmp(players[i].shortname, bus_focused) == 0)
                return i;
    return -1;
}

char *daemon_player_request(PwDaemon *d, char *line) {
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
        n_copies = g_bus->n_players;
        for (int i = 0; i < n_copies; i++)
            copies[i] = g_bus->players[i];
        s_copy(bus_focused, sizeof(bus_focused), g_bus->focused_player);
    }

    char stream_name[256] = {0};
    pw_loop_lock(d->loop);
    int fidx = daemon_focused_stream_index(d, bus_focused);
    if (fidx >= 0)
        s_copy(stream_name, sizeof(stream_name), d->streams[fidx].name);
    pw_loop_unlock(d->loop);

    char focused_shortname[64] = {0};
    int eff_idx = effective_focused_index(copies, n_copies, bus_focused, stream_name);
    s_copy(focused_shortname, sizeof(focused_shortname),
           eff_idx >= 0 ? copies[eff_idx].shortname : bus_focused);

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
                root = mpris_player_stopped("player", true);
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
                root = mpris_player_stopped("player", true);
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
                root = mpris_player_stopped("player", true);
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
