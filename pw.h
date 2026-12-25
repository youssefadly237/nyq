#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct spa_dict;
struct spa_pod;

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
