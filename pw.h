#pragma once

#include <stdbool.h>
#include <stdint.h>

struct spa_pod;

/* One-shot sink operations. All block until complete then return.
 * Return 0 on success, -1 on error. */

int pw_oneshot_status(void);   /* print sink JSON to stdout */
int pw_oneshot_vol_up(void);   /* volume +5% */
int pw_oneshot_vol_down(void); /* volume -5% */
int pw_oneshot_mute(void);     /* toggle mute */
int pw_oneshot_sink_next(void);
int pw_oneshot_sink_prev(void);

/* Per-app stream control. NAME matches the app/player name, VALUE is a
 * level ("0.5", "+0.05", "-0.05") or a mute mode ("on", "off", "toggle"),
 * NULL to just print the current state. */
int pw_app_volume(const char *name, const char *value);
int pw_app_mute(const char *name, const char *value);

/* Parse SPA_PARAM_Route index/device/direction. Returns 0 on success. */
int pw_parse_route(const struct spa_pod *param, uint32_t *index, uint32_t *device,
                   uint32_t *direction);

/* Parse SPA_PARAM_Props channel volumes and mute. muted is always set when
 * given; returns 0 when a Float volume array was found. */
int pw_parse_volumes(const struct spa_pod *param, const float **vols, uint32_t *n_channels,
                     bool *muted);
