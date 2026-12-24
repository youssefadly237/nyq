#include "util.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <cJSON.h>

/* write() has warn_unused_result, (void) cast does not suppress it on gcc.
 * This wrapper silences it for best-effort fire-and-forget writes. */
static void write_all(int fd, const char *buf, int n) {
    while (n > 0) {
        ssize_t w = write(fd, buf, (size_t)n);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        buf += w;
        n -= (int)w;
    }
}

int runtime_file_path(char *buf, size_t len, const char *name) {
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (!runtime)
        return -1;

    int n = snprintf(buf, len, "%s/%s", runtime, name);
    return (n < 0 || (size_t)n >= len) ? -1 : 0;
}

/* 3 = exact, 2 = dot-component prefix, 1 = substring, 0 = no match */
int name_match_rank(const char *candidate, const char *name) {
    if (!name || !name[0])
        return 3;
    if (strcasecmp(candidate, name) == 0)
        return 3;

    size_t clen = strlen(candidate);
    size_t nlen = strlen(name);
    if (nlen < clen && strncasecmp(candidate, name, nlen) == 0 && candidate[nlen] == '.')
        return 2;
    if (clen < nlen && strncasecmp(name, candidate, clen) == 0 && name[clen] == '.')
        return 2;
    if (strcasestr(candidate, name))
        return 1;
    return 0;
}

float linear_to_perceptual(float linear) {
    return cbrtf(linear);
}

float perceptual_to_linear(float perceptual) {
    return perceptual * perceptual * perceptual;
}

float volume_parse_level(const char *s) {
    if (!s || !s[0])
        return -1;
    char *end = NULL;
    double v = strtod(s, &end);
    if (end == s)
        return -1;
    if (*end == '%') {
        if (end[1] != '\0')
            return -1;
        v /= 100.0;
    } else if (*end != '\0') {
        return -1;
    }
    if (v < 0.0)
        v = 0.0;
    if (v > 1.0)
        v = 1.0;
    return (float)v;
}

float volume_step(float level, int delta) {
    int pct = (int)roundf(level * 100.0f);

    if (pct % 5 == 0) {
        pct += delta;
    } else if (delta > 0) {
        pct = (pct / 5 + 1) * 5;
    } else {
        pct = (pct / 5) * 5;
    }

    if (pct > 100)
        pct = 100;
    if (pct < 0)
        pct = 0;

    return pct / 100.0f;
}

const char *volume_icon(float level, bool muted) {
    if (muted || level == 0.0f)
        return "";
    if (level < 0.33f)
        return "";
    if (level < 0.66f)
        return "";
    return "";
}

int parse_name_json(const char *json, char *buf, int len) {
    cJSON *root = cJSON_Parse(json);
    if (!root)
        return -1;

    cJSON *name = cJSON_GetObjectItemCaseSensitive(root, "name");
    if (!cJSON_IsString(name) || !name->valuestring) {
        cJSON_Delete(root);
        return -1;
    }

    s_copy(buf, len, name->valuestring);
    cJSON_Delete(root);
    return 0;
}

char *json_line(cJSON *root) {
    char *str = cJSON_PrintUnformatted(root);
    if (!str)
        return NULL;

    size_t len = strlen(str);
    char *line = malloc(len + 2);
    if (line) {
        memcpy(line, str, len);
        line[len] = '\n';
        line[len + 1] = '\0';
    }
    cJSON_free(str);
    return line;
}

void emit_json(int fd, cJSON *root) {
    char *line = json_line(root);
    if (!line)
        return;

    write_all(fd, line, strlen(line));
    free(line);
}

void emit_sink(int fd, float level, bool muted) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "sink");
    cJSON_AddNumberToObject(root, "level", (double)level);
    cJSON_AddBoolToObject(root, "muted", muted);
    cJSON_AddStringToObject(root, "icon", volume_icon(level, muted));

    emit_json(fd, root);
    cJSON_Delete(root);
}

void emit_sink_list(int fd, cJSON *sinks) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "sink-list");
    cJSON_AddItemToObject(root, "sinks", sinks);
    emit_json(fd, root);
    cJSON_Delete(root);
}

void emit_player(int fd, const char *name, const char *title, const char *artist,
                 const char *status, double volume) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "player");
    cJSON_AddStringToObject(root, "name", name ? name : "");
    cJSON_AddStringToObject(root, "title", title ? title : "");
    cJSON_AddStringToObject(root, "artist", artist ? artist : "");
    cJSON_AddStringToObject(root, "status", status ? status : "Stopped");
    cJSON_AddNumberToObject(root, "volume", volume);

    emit_json(fd, root);
    cJSON_Delete(root);
}

void emit_player_list(int fd, cJSON *players) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "player-list");
    cJSON_AddItemToObject(root, "players", players);
    emit_json(fd, root);
    cJSON_Delete(root);
}
