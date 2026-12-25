#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <cJSON.h>

#include <systemd/sd-journal.h>
#include <syslog.h>

#define log_err(fmt, ...)                                                                          \
    do {                                                                                           \
        fprintf(stderr, "nyq: " fmt "\n", ##__VA_ARGS__);                                          \
        sd_journal_print(LOG_ERR, fmt, ##__VA_ARGS__);                                             \
    } while (0)

#define log_warn(fmt, ...)                                                                         \
    do {                                                                                           \
        fprintf(stderr, "nyq: " fmt "\n", ##__VA_ARGS__);                                          \
        sd_journal_print(LOG_WARNING, fmt, ##__VA_ARGS__);                                         \
    } while (0)

#define log_info(fmt, ...)                                                                         \
    do {                                                                                           \
        fprintf(stderr, "nyq: " fmt "\n", ##__VA_ARGS__);                                          \
        sd_journal_print(LOG_INFO, fmt, ##__VA_ARGS__);                                            \
    } while (0)

/* Build "$XDG_RUNTIME_DIR/name" into buf. Returns 0 on success. */
int runtime_file_path(char *buf, size_t len, const char *name);

/* Rank a name against a query: 3 = exact, 2 = dot-component prefix,
 * 1 = substring, 0 = no match. */
int name_match_rank(const char *candidate, const char *name);

/* Volume math
 * PipeWire wire format: linear (0.0-1.0)
 * Display/user-facing: perceptual (cubic root)
 */
float linear_to_perceptual(float linear);     /* cbrtf */
float perceptual_to_linear(float perceptual); /* v^3  */

/* Snap level (0.0-1.0 perceptual) to nearest 5% step, apply delta (+5 or -5) */
float volume_step(float level, int delta);

/* Parse a level ("0.5" or "50%") clamped to 0.0-1.0, or -1 on failure. */
float volume_parse_level(const char *s);

/* Icon name for current volume state */
const char *volume_icon(float level, bool muted);

/* Parse {"name":"..."} -> writes into buf (max len), returns 0 on success */
int parse_name_json(const char *json, char *buf, int len);

/* Serialize a cJSON object as one newline-terminated line (malloc'd), or
 * NULL on failure. The caller keeps ownership of root. */
char *json_line(cJSON *root);

/* Emit a JSON object to fd as one line; frees nothing, caller owns root. */
void emit_json(int fd, cJSON *root);

/* Emit sink event JSON to fd */
void emit_sink(int fd, float level, bool muted);

/* Emit sink list JSON (type: sink-list, array of {name, level, muted, icon, default}) */
void emit_sink_list(int fd, cJSON *sinks);

/* Emit player event JSON to fd */
void emit_player(int fd, const char *name, const char *title, const char *artist,
                 const char *status, double volume);

/* Emit player list JSON (type: player-list, array of {name, title, artist, status, volume,
 * focused}) */
void emit_player_list(int fd, cJSON *players);

/* Bounded string copy: copies src into dst (dst_size bytes), always null-terminates.
 * Returns dst. No-op if dst_size is 0. */
static inline char *s_copy(char *dst, size_t dst_size, const char *src) {
    if (dst_size == 0)
        return dst;
    size_t n = strlen(src);
    if (n >= dst_size)
        n = dst_size - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
    return dst;
}
