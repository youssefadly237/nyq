#include "format.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} Buffer;

static void buffer_add(Buffer *b, const char *s, size_t n) {
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 64;
        while (cap < b->len + n + 1)
            cap *= 2;
        char *data = realloc(b->data, cap);
        if (!data)
            return;
        b->data = data;
        b->cap = cap;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static const char *trim(char *s) {
    while (*s && isspace((unsigned char)*s))
        s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1]))
        s[--n] = '\0';
    return s;
}

/* JSON value as display text: strings as-is, arrays use their first item,
 * numbers and bools formatted. */
static const char *json_text(cJSON *item, char *buf, size_t len) {
    if (!item)
        return "";
    if (cJSON_IsString(item))
        return item->valuestring ? item->valuestring : "";
    if (cJSON_IsNumber(item)) {
        snprintf(buf, len, "%g", item->valuedouble);
        return buf;
    }
    if (cJSON_IsBool(item))
        return cJSON_IsTrue(item) ? "true" : "false";
    if (cJSON_IsArray(item))
        return json_text(cJSON_GetArrayItem(item, 0), buf, len);
    return "";
}

static char *lookup(cJSON *context, const char *key) {
    char buf[64];
    return strdup(json_text(cJSON_GetObjectItemCaseSensitive(context, key), buf, sizeof(buf)));
}

static char *format_duration(const char *value) {
    double seconds = strtod(value, NULL);
    if (seconds < 0)
        seconds = 0;

    long total = (long)seconds;
    long h = total / 3600;
    long m = (total % 3600) / 60;
    long s = total % 60;

    char buf[32];
    if (h > 0)
        snprintf(buf, sizeof(buf), "%ld:%02ld:%02ld", h, m, s);
    else
        snprintf(buf, sizeof(buf), "%ld:%02ld", m, s);
    return strdup(buf);
}

/* Evaluate one argument: a quoted literal, a number, or a variable. */
static char *eval_arg(const char *arg, cJSON *context) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s", arg);
    const char *a = trim(tmp);

    size_t n = strlen(a);
    if (n >= 2 && a[0] == '"' && a[n - 1] == '"') {
        char *out = strndup(a + 1, n - 2);
        return out;
    }
    if (n > 0 && (isdigit((unsigned char)a[0]) || a[0] == '-' || a[0] == '.'))
        return strdup(a);
    return lookup(context, a);
}

static char *apply_function(const char *fname, const char *arg1, const char *arg2, cJSON *context) {
    char *v1 = eval_arg(arg1, context);
    char *v2 = arg2 ? eval_arg(arg2, context) : NULL;
    char *result = NULL;

    if (strcmp(fname, "lc") == 0) {
        for (char *c = v1; *c; c++)
            *c = (char)tolower((unsigned char)*c);
        result = strdup(v1);
    } else if (strcmp(fname, "uc") == 0) {
        for (char *c = v1; *c; c++)
            *c = (char)toupper((unsigned char)*c);
        result = strdup(v1);
    } else if (strcmp(fname, "duration") == 0) {
        result = format_duration(v1);
    } else if (strcmp(fname, "trunc") == 0) {
        long max = v2 ? strtol(v2, NULL, 10) : 0;
        if (max < 0)
            max = 0;
        result = strndup(v1, (size_t)max);
    } else if (strcmp(fname, "default") == 0) {
        result = strdup(v1[0] ? v1 : (v2 ? v2 : ""));
    } else if (strcmp(fname, "keys") == 0) {
        Buffer b = {0};
        cJSON *item = NULL;
        cJSON_ArrayForEach(item, context) {
            if (!item->string)
                continue;
            if (b.len > 0)
                buffer_add(&b, ", ", 2);
            buffer_add(&b, item->string, strlen(item->string));
        }
        buffer_add(&b, "", 0);
        result = b.data ? b.data : strdup("");
    } else {

        result = strdup(v1);
    }

    free(v1);
    free(v2);
    return result;
}

static char *eval_expr(char *expr, cJSON *context) {
    expr = (char *)trim(expr);

    char *open = strchr(expr, '(');
    size_t n = strlen(expr);
    if (open && n > 0 && expr[n - 1] == ')') {
        char fname[32];
        size_t flen = (size_t)(open - expr);
        if (flen >= sizeof(fname))
            flen = sizeof(fname) - 1;
        memcpy(fname, expr, flen);
        fname[flen] = '\0';

        char inside[256];
        size_t ilen = n - flen - 2;
        if (ilen >= sizeof(inside))
            ilen = sizeof(inside) - 1;
        memcpy(inside, open + 1, ilen);
        inside[ilen] = '\0';

        char *arg1 = inside;
        char *arg2 = NULL;
        char *comma = strchr(inside, ',');
        if (comma) {
            *comma = '\0';
            arg2 = comma + 1;
        }
        return apply_function(fname, arg1, arg2, context);
    }

    return lookup(context, expr);
}

char *format_render(const char *fmt, cJSON *context) {
    Buffer out = {0};
    buffer_add(&out, "", 0);

    const char *p = fmt;
    while (*p) {
        if (p[0] == '{' && p[1] == '{') {
            const char *end = strstr(p + 2, "}}");
            if (!end) {
                buffer_add(&out, p, strlen(p));
                break;
            }
            size_t n = (size_t)(end - (p + 2));
            char expr[256];
            if (n >= sizeof(expr))
                n = sizeof(expr) - 1;
            memcpy(expr, p + 2, n);
            expr[n] = '\0';

            char *value = eval_expr(expr, context);
            buffer_add(&out, value, strlen(value));
            free(value);
            p = end + 2;
        } else {
            buffer_add(&out, p, 1);
            p++;
        }
    }
    return out.data;
}

cJSON *format_metadata_context(const cJSON *meta, const char *name) {
    cJSON *ctx = meta ? cJSON_Duplicate(meta, true) : cJSON_CreateObject();
    if (name)
        cJSON_AddStringToObject(ctx, "name", name);
    const cJSON *len = meta ? cJSON_GetObjectItemCaseSensitive(meta, "mpris:length") : NULL;
    if (cJSON_IsNumber(len))
        cJSON_AddNumberToObject(ctx, "length", len->valuedouble / 1000000.0);
    const cJSON *mi = NULL;
    cJSON_ArrayForEach(mi, meta) {
        const char *colon = mi->string ? strchr(mi->string, ':') : NULL;
        if (colon && !cJSON_GetObjectItemCaseSensitive(ctx, colon + 1))
            cJSON_AddItemToObject(ctx, colon + 1, cJSON_Duplicate(mi, true));
    }
    return ctx;
}
