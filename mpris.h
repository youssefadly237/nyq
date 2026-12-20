#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include <cJSON.h>
#include <systemd/sd-bus.h>

/* One-shot MPRIS player operations via sd-bus.
 * All functions print JSON to stdout and return 0 on success, -1 on error.
 * If no player is running, a Stopped event is printed and 0 returned. */

/* Which players a command applies to. All fields are optional. */
typedef struct {
    const char *player; /* ordered comma list, %any allowed */
    const char *ignore; /* comma list */
    bool all;           /* act on every selected player, not just the first */
} MprisSelection;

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
int mpris_oneshot_cycle_next(void);
int mpris_oneshot_cycle_prev(void);

void mpris_set_format(const char *fmt);

/* Print every MPRIS player name. */
int mpris_list_players(void);

#define MPRIS_MAX_PLAYERS 16

/* Player state shared by the daemon and the one-shot commands. The stream
 * fields are only filled by the daemon. */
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

/* Resolve NAME to a full MPRIS bus name; the best match wins. */
int mpris_resolve_player(sd_bus *bus, const char *name, char *buf, size_t len);

/* List players that are Playing or Paused, optionally filtered by NAME. */
int mpris_list_active_players(sd_bus *bus, const char *filter, MprisPlayer *out, int max);

/* Rank a player name against NAME: 3 = exact, 2 = dot-component prefix,
 * 1 = substring, 0 = no match. */
int mpris_match_rank(const char *player, const char *name);

/* Fill status, volume, title and artist from the player. Returns -1 when
 * the player cannot be reached. */
int mpris_fetch_player_state(sd_bus *bus, MprisPlayer *p);

/* Fill unique_name / pid from the bus name. */
int mpris_resolve_unique(sd_bus *bus, MprisPlayer *p);
int mpris_resolve_pid(sd_bus *bus, MprisPlayer *p);

/* Fill root with the player fields shared by the daemon events and the
 * one-shot player list. */
void mpris_player_add_json(cJSON *root, const MprisPlayer *p);

/* Path to the focused-player state file ($XDG_RUNTIME_DIR/nyq.state),
 * or NULL when XDG_RUNTIME_DIR is unset. */
const char *mpris_state_path(void);

/* Write the focused player ("" for none) to the state file. No-op when
 * XDG_RUNTIME_DIR is unset. */
void mpris_state_write(const char *player_name);

/* Read the focused player, newline stripped, into buf. */
void mpris_state_read(char *buf, int len);

/* "org.mpris.MediaPlayer2.brave.instance84347" -> "brave" */
void mpris_short_name(const char *busname, char *buf, size_t len);
