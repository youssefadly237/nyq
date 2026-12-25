#pragma once

#include "sock.h"
#include "mpris.h"
#include "pw.h"

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

#include <pipewire/pipewire.h>

/* Constants */

#define MAX_SINKS 32
#define MAX_STREAMS 64
#define MAX_PW_CLIENTS 64
#define MAX_PLAYERS MPRIS_MAX_PLAYERS
#define MAX_CLIENTS SOCK_MAX_CLIENTS

#define MPRIS_PREFIX "org.mpris.MediaPlayer2."
#define MPRIS_PATH "/org/mpris/MediaPlayer2"
#define MPRIS_PLAYER_IF "org.mpris.MediaPlayer2.Player"
#define MPRIS_PROPS_IF "org.freedesktop.DBus.Properties"
#define DBUS_NAME "org.freedesktop.DBus"
#define DBUS_PATH "/org/freedesktop/DBus"

/* Socket clients live in daemon_run; callbacks reach them through here. */
typedef struct {
    SockClient *clients;
    int *n_clients;
    int epfd;
} ServerState;

extern ServerState *g_server;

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

const char *kind_name(enum EventKind kind);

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

typedef struct {
    struct pw_loop *loop;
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

} PwDaemon;

extern PwDaemon *g_pw;

typedef struct BusDaemon {
    sd_bus *bus;
    sd_bus_slot *props_slot;
    sd_bus_slot *name_slot;
    sd_bus_slot *switch_slot;
    MprisPlayer players[MAX_PLAYERS];
    int n_players;
    char focused_player[64];
} BusDaemon;

extern BusDaemon *g_bus;

/* Cross-module functions */

cJSON *build_snapshot(const char *changed);
bool has_snapshot_client(SockClient *clients, int n_clients);
void clients_epoll_update(int epfd, SockClient *clients, int n_clients);
void emit_event_json(cJSON *root);
void emit_internal(enum EventKind kind);
void push_sink_switch_event(const char *name);
cJSON *sink_to_json(const DaemonSink *sink, bool is_default);
void push_sink_event(const DaemonSink *sink, bool is_default, enum EventKind kind);
cJSON *stream_to_json(const DaemonStream *stream, const char *event);
void push_stream_event(const DaemonStream *stream, enum EventKind kind);
cJSON *player_to_json(const MprisPlayer *p);
void push_player_event(const MprisPlayer *p, enum EventKind kind);
DaemonPwClient *pw_find_client(PwDaemon *d, uint32_t id);
void push_stream_player_event(DaemonStream *stream, double volume, bool muted,
                              enum NodeChange change);
MprisPlayer *bus_find_by_name(BusDaemon *b, const char *name);
MprisPlayer *bus_find_by_pid(BusDaemon *b, pid_t pid);
MprisPlayer *bus_find_by_busname(BusDaemon *b, const char *busname);
void bus_flush_pending_fetches(BusDaemon *b);
void bus_discover_players(BusDaemon *b);
bool daemon_stream_has_player(const char *name);
DaemonSink *stream_sink(PwDaemon *d, uint32_t stream_node);
int daemon_focused_stream_index(PwDaemon *d, const char *bus_focused_name);
void daemon_sink_send_volume(DaemonSink *sink, float level);
char *daemon_focus_request(PwDaemon *d, int dir, const char *name);
void daemon_advance_focus(PwDaemon *d, int dir, int exclude_idx);
char *daemon_apply_request(PwDaemon *d, char *line);
extern const struct pw_registry_events registry_events_daemon;
float daemon_step_toward(float actual, float desired);
int on_properties_changed(sd_bus_message *m, void *userdata, sd_bus_error *err);
int on_name_owner_changed(sd_bus_message *m, void *userdata, sd_bus_error *err);
int on_player_switched(sd_bus_message *m, void *userdata, sd_bus_error *err);
char *daemon_player_request(PwDaemon *d, char *line);
int effective_focused_index(const MprisPlayer *players, int n, const char *bus_focused,
                            const char *stream_name);
