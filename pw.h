#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct spa_dict;
struct spa_pod;

/* One-shot sink operations. All block until complete then return.
 * Return 0 on success, -1 on error. */

int pw_oneshot_status(void);   /* print sink JSON to stdout */
int pw_oneshot_vol_up(void);   /* volume +5% */
int pw_oneshot_vol_down(void); /* volume -5% */
int pw_oneshot_mute(void);     /* toggle mute */
int pw_oneshot_sink_next(void);
int pw_oneshot_sink_prev(void);

/* Per-app stream control. NAME matches an app/player name; the caller
 * resolves the focused player when it omits one.
 * volume: has_value false prints the current state.
 * mute: mode -1 toggles, 0 unmutes, 1 mutes.
 * move: direction 0 moves to sink, +1/-1 cycles to the next/previous sink. */
int pw_app_volume(const char *name, bool has_value, bool relative, double value);
int pw_app_mute(const char *name, int mode);
int pw_app_move(const char *name, int direction, const char *sink);
/* Cycle the focused stream (+1/-1) and store it for later app commands. */
int pw_app_cycle(int direction);

/* Name of the stream chosen by app cycle, or -1. */
int pw_focused_stream(char *buf, size_t len);

/* Link routing table shared by the daemon and the one-shot commands. */
#define PW_MAX_LINKS 64

typedef struct {
    uint32_t id;
    uint32_t output_node;
    uint32_t input_node;
} PwLink;

typedef struct {
    PwLink items[PW_MAX_LINKS];
    int n_links;
} PwLinkMap;

/* Track a Link global. Returns true when the map changed. */
bool pw_link_map_add(PwLinkMap *map, uint32_t id, const struct spa_dict *props);
bool pw_link_map_remove(PwLinkMap *map, uint32_t id);

/* Node on the input side of a link whose output is output_node, or 0. */
uint32_t pw_link_map_target(const PwLinkMap *map, uint32_t output_node);

/* Parse SPA_PARAM_Route index/device/direction. Returns 0 on success. */
int pw_parse_route(const struct spa_pod *param, uint32_t *index, uint32_t *device,
                   uint32_t *direction);

/* Parse SPA_PARAM_Props channel volumes and mute. muted is always set when
 * given; returns 0 when a Float volume array was found. */
int pw_parse_volumes(const struct spa_pod *param, const float **vols, uint32_t *n_channels,
                     bool *muted);
