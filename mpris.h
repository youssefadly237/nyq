#pragma once

#include <stddef.h>

/* One-shot MPRIS player operations via sd-bus.
 * NAME is a partial match: "spotify" matches "org.mpris.MediaPlayer2.spotify".
 * If NAME is NULL, the first available player is used.
 * All functions print JSON to stdout and return 0 on success, -1 on error.
 * If player is not running, prints a Stopped event and returns 0. */

int mpris_oneshot_status(const char *name);
int mpris_oneshot_play_pause(const char *name);
int mpris_oneshot_track_next(const char *name);
int mpris_oneshot_track_prev(const char *name);
int mpris_oneshot_vol_up(const char *name);
int mpris_oneshot_vol_down(const char *name);
int mpris_oneshot_cycle_next(void);
int mpris_oneshot_cycle_prev(void);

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
