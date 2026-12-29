/* Borrowed strings live as long as the parsed request. Array containers
 * are owned by the caller and released with lp_free. */
#ifndef LAPLACE_READER_INPUT_H
#define LAPLACE_READER_INPUT_H
#include "laplace/laplace.h"
#include "laplace/json.h"
#include <limits.h>
#include <string.h>

static inline const char *lp_input_jvalue(const lp_json *j, const char *key) {
    return lp_json_text(j, lp_json_get(j, LP_JSON_ROOT, key), NULL);
}

static inline int lp_input_jstr(const lp_json *j, const char *key, char *out, size_t cap) {
    size_t n = 0;
    const char *s = lp_json_string(j, lp_json_get(j, LP_JSON_ROOT, key), &n);
    int ok = s && n < cap && !memchr(s, 0, n);
    if (ok) { memcpy(out, s, n); out[n] = 0; }
    return ok;
}

static inline int lp_input_jint(const lp_json *j, const char *key, int *out) {
    int64_t v;
    int ok = lp_json_integer(j, lp_json_get(j, LP_JSON_ROOT, key), &v) && v >= INT_MIN && v <= INT_MAX;
    if (ok) *out = (int)v;
    return ok;
}

static inline const char *lp_input_input_field(const lp_json *j, const char *key) {
    size_t n = 0;
    const char *s = lp_json_string(j, lp_json_get(j, LP_JSON_ROOT, key), &n);
    return s && n && !memchr(s, 0, n) ? s : NULL;
}

static inline size_t lp_input_parse_str_array(const lp_json *j, const char *key, const char ***items) {
    uint32_t list = lp_json_get(j, LP_JSON_ROOT, key);
    *items = NULL;
    if (lp_json_kind(j, list) != LP_JSON_ARRAY) return 0;
    uint32_t count = lp_json_count(j, list);
    if (!count || count > INT_MAX) return 0; /* downstream ordinals are signed int */
    const char **values = lp_alloc(sizeof *values * count);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t item = lp_json_item(j, list, i);
        if (lp_json_kind(j, item) == LP_JSON_OBJECT) item = lp_json_get(j, item, "text");
        size_t n = 0;
        const char *s = lp_json_string(j, item, &n);
        if (!s || memchr(s, 0, n)) { lp_free(values); return 0; }
        values[i] = s;
    }
    *items = values;
    return count;
}

#endif
