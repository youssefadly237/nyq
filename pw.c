#include "pw.h"

#include <stdlib.h>

#include <pipewire/pipewire.h>
#include <spa/param/props.h>
#include <spa/param/route.h>
#include <spa/pod/parser.h>

int pw_parse_route(const struct spa_pod *param, uint32_t *index, uint32_t *device,
                   uint32_t *direction) {
    if (!param)
        return -1;

    uint32_t idx = UINT32_MAX, dev = UINT32_MAX, dir = UINT32_MAX;
    spa_pod_parse_object(param, SPA_TYPE_OBJECT_ParamRoute, NULL, SPA_PARAM_ROUTE_index,
                         SPA_POD_OPT_Int(&idx), SPA_PARAM_ROUTE_device, SPA_POD_OPT_Int(&dev),
                         SPA_PARAM_ROUTE_direction, SPA_POD_OPT_Id(&dir));
    if (idx == UINT32_MAX || dev == UINT32_MAX)
        return -1;

    *index = idx;
    *device = dev;
    *direction = dir;
    return 0;
}

bool pw_link_map_add(PwLinkMap *map, uint32_t id, const struct spa_dict *props) {
    const char *out_str = props ? spa_dict_lookup(props, PW_KEY_LINK_OUTPUT_NODE) : NULL;
    const char *in_str = props ? spa_dict_lookup(props, PW_KEY_LINK_INPUT_NODE) : NULL;
    if (!out_str || !in_str)
        return false;

    int idx = -1;
    for (int i = 0; i < PW_MAX_LINKS; i++) {
        if (map->items[i].id == 0) {
            idx = i;
            break;
        }
    }
    if (idx < 0)
        return false;

    if (idx >= map->n_links)
        map->n_links = idx + 1;
    map->items[idx].id = id;
    map->items[idx].output_node = (uint32_t)strtoul(out_str, NULL, 10);
    map->items[idx].input_node = (uint32_t)strtoul(in_str, NULL, 10);
    return true;
}

bool pw_link_map_remove(PwLinkMap *map, uint32_t id) {
    for (int i = 0; i < map->n_links; i++) {
        if (map->items[i].id == id) {
            map->items[i].id = 0;
            return true;
        }
    }
    return false;
}

uint32_t pw_link_map_target(const PwLinkMap *map, uint32_t output_node) {
    for (int i = 0; i < map->n_links; i++)
        if (map->items[i].id != 0 && map->items[i].output_node == output_node)
            return map->items[i].input_node;
    return 0;
}

int pw_parse_volumes(const struct spa_pod *param, const float **vols, uint32_t *n_channels,
                     bool *muted) {
    if (!param)
        return -1;

    uint32_t n_vals = 0, val_size = 0, val_type = 0;
    const void *arr_body = NULL;
    bool m = muted ? *muted : false;

    spa_pod_parse_object(param, SPA_TYPE_OBJECT_Props, NULL, SPA_PROP_channelVolumes,
                         SPA_POD_OPT_Array(&val_size, &val_type, &n_vals, &arr_body), SPA_PROP_mute,
                         SPA_POD_OPT_Bool(&m));

    if (muted)
        *muted = m;
    if (!arr_body || val_type != SPA_TYPE_Float || n_vals == 0)
        return -1;

    if (vols)
        *vols = arr_body;
    if (n_channels)
        *n_channels = n_vals;
    return 0;
}
