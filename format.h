#pragma once

#include <cJSON.h>

/* Render a playerctl-style template against a JSON context.
 * Supports {{ key }} and {{ func(key) }} / {{ func(key, arg) }} with the
 * functions lc, uc, duration, trunc, default and keys. Returns a malloc'd
 * string. */
char *format_render(const char *fmt, cJSON *context);

/* Flatten a metadata object into a --format context: duplicate it, add
 * "name", a seconds "length", and each key also under its suffix after
 * the first ':'. Caller owns the result. */
cJSON *format_metadata_context(const cJSON *meta, const char *name);
