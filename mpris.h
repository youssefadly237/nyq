#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include <cJSON.h>
#include <systemd/sd-bus.h>

/* Which players a command applies to. All fields are optional. */
typedef struct {
    const char *player; /* ordered comma list, %any allowed */
    const char *ignore; /* comma list */
    bool all;           /* act on every selected player, not just the first */
} MprisSelection;

typedef enum {
    MPRIS_CMD_PLAY_PAUSE,
    MPRIS_CMD_PLAY,
    MPRIS_CMD_PAUSE,
    MPRIS_CMD_STOP,
    MPRIS_CMD_TRACK_NEXT,
    MPRIS_CMD_TRACK_PREV,
    MPRIS_CMD_SEEK,
    MPRIS_CMD_SEEK_ABS,
    MPRIS_CMD_VOL_UP,
    MPRIS_CMD_VOL_DOWN,
    MPRIS_CMD_VOLUME,
    MPRIS_CMD_LOOP,
    MPRIS_CMD_SHUFFLE,
    MPRIS_CMD_OPEN,
} MprisCmd;

bool mpris_selection_matches(const MprisSelection *sel, const char *busname);

/* One-shot fallbacks used when the daemon is not running. All print
 * JSON to stdout and return 0 on success, -1 on error. */
int mpris_oneshot_status(const MprisSelection *sel);
int mpris_oneshot_play_pause(const MprisSelection *sel);
int mpris_oneshot_play(const MprisSelection *sel);
int mpris_oneshot_pause(const MprisSelection *sel);
int mpris_oneshot_stop(const MprisSelection *sel);
int mpris_oneshot_track_next(const MprisSelection *sel);
int mpris_oneshot_track_prev(const MprisSelection *sel);
int mpris_oneshot_position(const MprisSelection *sel);
int mpris_oneshot_seek(const MprisSelection *sel, const char *offset);
int mpris_oneshot_seek_abs(const MprisSelection *sel, const char *position);
int mpris_oneshot_vol_up(const MprisSelection *sel);
int mpris_oneshot_vol_down(const MprisSelection *sel);
int mpris_oneshot_volume(const MprisSelection *sel, const char *level);
int mpris_oneshot_loop(const MprisSelection *sel, const char *mode);
int mpris_oneshot_shuffle(const MprisSelection *sel, const char *mode);
int mpris_oneshot_open(const MprisSelection *sel, const char *uri);
int mpris_oneshot_metadata(const MprisSelection *sel, int nargs, char *const *args);

void mpris_set_format(const char *fmt);

/* Print every MPRIS player name. */
int mpris_list_players(void);

/* Apply one action to a player and return its fresh state as a JSON
 * object the caller owns (type "player", "loop" or "shuffle"). */
cJSON *mpris_apply_action(sd_bus *bus, const char *busname, MprisCmd cmd, const char *arg);

/* {"type":"player","name":name,"status":"Stopped"}, with the daemon
 * socket "reply":true tag when reply is set. Caller owns the result. */
cJSON *mpris_player_stopped(const char *name, bool reply);

/* Raw Metadata property as a JSON object, or NULL when unavailable. */
cJSON *mpris_fetch_metadata_json(sd_bus *bus, const char *busname);

/* Look up a metadata key, accepting the bare name as well as xesam:/mpris:. */
cJSON *mpris_metadata_item(cJSON *meta, const char *key);

#define MPRIS_MAX_PLAYERS 16

/* Player state shared by the daemon and player command replies. The
 * stream fields are only filled by the daemon. */
typedef struct {
    char busname[128];
    char shortname[64];
    char unique_name[64];
    pid_t pid;
    char title[256];
    char artist[256];
    char status[32];
    double volume;
    char trackid[256];
    char art_url[512];
    int64_t length_us;
    double position;
    char loop_status[16];
    double rate;
    bool shuffle;
    bool can_control;
    bool can_play;
    bool can_pause;
    bool can_go_next;
    bool can_go_prev;
    bool can_seek;
    bool has_stream_muted;
    bool stream_muted;
    bool needs_fetch;
} MprisPlayer;

/* Resolve targets from a player list: an explicit --player list wins,
 * else the focused player first, then the rest. Truncated to one
 * target unless sel->all. Returns the target count. */
int mpris_resolve_targets(const MprisPlayer *players, int n_players, const MprisSelection *sel,
                          const char *focused_shortname, char out[][128], int max);

/* Fill status, volume, title and artist from the player. Returns -1 when
 * the player cannot be reached. */
int mpris_fetch_player_state(sd_bus *bus, MprisPlayer *p);

/* Fill unique_name / pid from the bus name. */
int mpris_resolve_unique(sd_bus *bus, MprisPlayer *p);
int mpris_resolve_pid(sd_bus *bus, MprisPlayer *p);

/* Fill root with the player fields shared by the daemon events and
 * player command replies. */
void mpris_player_add_json(cJSON *root, const MprisPlayer *p);

/* "org.mpris.MediaPlayer2.brave.instance84347" -> "brave" */
void mpris_short_name(const char *busname, char *buf, size_t len);
