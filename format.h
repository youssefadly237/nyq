#pragma once

#include <cJSON.h>

/* Render a playerctl-style template against a JSON context.
 * Supports {{ key }} and {{ func(key) }} / {{ func(key, arg) }} with the
 * functions lc, uc, duration, trunc, default and keys. Returns a malloc'd
 * string. */
char *format_render(const char *fmt, cJSON *context);
