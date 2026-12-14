#ifndef LAPLACE_RECIPE_PAIR_H
#define LAPLACE_RECIPE_PAIR_H

/* Parameterized parallel bitext pair matching, ISO 639-3 normalization, and
 * pair-local key-domain scoping (shared across ingest, say, and recipe loading). */
#include "engine.h"
#include "laplace/os.h"
#include "laplace/highway.h"
#include <blake3.h>
#include <ctype.h>
#include <unicode/uloc.h>
#include <stdio.h>
#include <string.h>

enum { PAIR_ROLE_NONE = 0, PAIR_ROLE_LEAD = 1, PAIR_ROLE_PARTNER = 2 };

typedef struct {
    uint8_t active;
    uint8_t role;
    char pair[64];
    char lang[32];
    char partner[32];
    char iso3[8];
} PairBinding;

/* Preserve the complete publisher tag in the path and pair domain. An
 * unregistered region/script variant does not identify a spoken variety.
 * Resolve exact aliases first, then the primary subtag. ICU also serves the
 * initial file inventory before the installed highway is mapped. */
static inline int lp_recipe_iso639_3(const char *tag, char out[8]){
    if (!tag || !*tag || strlen(tag) >= 32) return 0;
    char code[32];
    strcpy(code, tag);
    for (size_t i=0; code[i]; i++) {
        if (isalnum((unsigned char)code[i])) continue;
        if ((code[i]!='-' && code[i]!='_') || !i || !isalnum((unsigned char)code[i+1])) return 0;
    }
    for (;;) {
        const lp_tier0_record *record = HW ? lp_highway_resolve(HW, "language", code) : NULL;
        if (record) {
            const char *const *parts = NULL;
            size_t n = lp_highway_identifier_parts_for_id(HW, &record->id, &parts);
            if (n != 1 || !parts || !parts[0] || strlen(parts[0]) != 3) return 0;
            memcpy(out, parts[0], 4);
            return 1;
        }
        char *suffix = strpbrk(code, "-_");
        if (!suffix) break;
        *suffix = 0;
    }
    const char *iso = uloc_getISO3Language(code);
    if (!iso || strlen(iso) != 3) return 0;
    memcpy(out, iso, 4);
    return 1;
}

static inline int lp_recipe_pair_bind(const char *pattern, const char *path, PairBinding *out){
    if (!pattern || !*pattern || !path || !*path) return 0;
    const char *tpl = strstr(pattern, "{l1}-{l2}.{lang}");
    if (!tpl || tpl[16]) return 0;
    size_t prefix_len = (size_t)(tpl - pattern);

    const char *b0 = path;
    for (const char *p = path; *p; p++) if (*p == '/' || *p == '\\') b0 = p + 1;
    char base[1024];
    if (strlen(b0) >= sizeof base) return 0;
    strcpy(base, b0);
    size_t bl = strlen(base);
    if (bl > 3 && !strcmp(base + bl - 3, ".gz")) base[bl -= 3] = 0;
    if (bl <= prefix_len || memcmp(base, pattern, prefix_len)) return 0;

    const char *rest = base + prefix_len;
    const char *dot = strrchr(rest, '.');
    if (!dot || dot == rest || !dot[1]) return 0;
    size_t pair_len = (size_t)(dot - rest);
    const char *side = dot + 1;
    size_t side_len = strlen(side);
    if (!pair_len || pair_len >= 64 || !side_len || side_len >= 32) return 0;

    for (size_t i = 0; i < pair_len; i++) {
        unsigned char c = (unsigned char)rest[i];
        if (!isalnum(c) && c != '-' && c != '_') return 0;
    }
    for (size_t i = 0; i < side_len; i++) {
        unsigned char c = (unsigned char)side[i];
        if (!isalnum(c) && c != '-' && c != '_') return 0;
    }

    const char *partner_ptr = NULL;
    size_t partner_len = 0;
    uint8_t role = PAIR_ROLE_NONE;
    if (pair_len > side_len + 1 && rest[pair_len - side_len - 1] == '-' &&
        !strncasecmp(rest + pair_len - side_len, side, side_len)) {
        role = PAIR_ROLE_PARTNER;
        partner_ptr = rest;
        partner_len = pair_len - side_len - 1;
    } else if (pair_len > side_len + 1 && rest[side_len] == '-' &&
               !strncasecmp(rest, side, side_len)) {
        role = PAIR_ROLE_LEAD;
        partner_ptr = rest + side_len + 1;
        partner_len = pair_len - side_len - 1;
    } else {
        return 0;
    }
    if (!partner_len || partner_len >= 32) return 0;
    if (side_len == partner_len && !strncasecmp(side, partner_ptr, side_len)) return 0;

    char l_side[32], l_partner[32], iso_side[8], iso_partner[8];
    for (size_t i = 0; i < side_len; i++) l_side[i] = (char)tolower((unsigned char)side[i]);
    l_side[side_len] = 0;
    for (size_t i = 0; i < partner_len; i++) l_partner[i] = (char)tolower((unsigned char)partner_ptr[i]);
    l_partner[partner_len] = 0;
    if (!lp_recipe_iso639_3(l_side, iso_side) || !lp_recipe_iso639_3(l_partner, iso_partner)) return 0;

    if (out) {
        memset(out, 0, sizeof *out);
        out->active = 1;
        out->role = role;
        for (size_t i = 0; i < pair_len; i++) out->pair[i] = (char)tolower((unsigned char)rest[i]);
        out->pair[pair_len] = 0;
        snprintf(out->lang, sizeof out->lang, "%s", l_side);
        snprintf(out->partner, sizeof out->partner, "%s", l_partner);
        snprintf(out->iso3, sizeof out->iso3, "%s", iso_side);
    }
    return 1;
}

static inline const char *lp_pair_role_name(uint8_t role){
    return role == PAIR_ROLE_LEAD ? "lead" : role == PAIR_ROLE_PARTNER ? "partner" : "";
}

static inline int lp_pair_is_token(const char *name){
    return name && (!strcmp(name, "{role}") || !strcmp(name, "{lang}") ||
                    !strcmp(name, "{partner}") || !strcmp(name, "{pair}") ||
                    !strcmp(name, "{iso3}"));
}

static inline const char *lp_pair_token_value(const PairBinding *pair, const char *name){
    if (!pair || !pair->active || !name) return "";
    if (!strcmp(name, "{role}")) return lp_pair_role_name(pair->role);
    if (!strcmp(name, "{lang}")) return pair->lang;
    if (!strcmp(name, "{partner}")) return pair->partner;
    if (!strcmp(name, "{pair}")) return pair->pair;
    if (!strcmp(name, "{iso3}")) return pair->iso3;
    return "";
}

static inline int lp_pair_expand(const char *src, const PairBinding *pair, char *out, size_t cap, int *had_token){
    if (had_token) *had_token = 0;
    if (!src || !strchr(src, '{')) return 0;
    size_t u = 0;
    int saw = 0;
    for (const char *p = src; *p; ) {
        if (*p == '{') {
            const char *end = strchr(p, '}');
            if (end && (size_t)(end - p + 1) < 32) {
                char tok[32];
                size_t tl = (size_t)(end - p + 1);
                memcpy(tok, p, tl);
                tok[tl] = 0;
                if (lp_pair_is_token(tok)) {
                    saw = 1;
                    const char *val = lp_pair_token_value(pair, tok);
                    if (!val[0]) { if (had_token) *had_token = 1; return 0; }
                    size_t vl = strlen(val);
                    if (u + vl >= cap) { if (had_token) *had_token = 1; return 0; }
                    memcpy(out + u, val, vl);
                    u += vl;
                    p = end + 1;
                    continue;
                }
            }
        }
        if (u + 1 >= cap) return 0;
        out[u++] = *p++;
    }
    if (had_token) *had_token = saw;
    if (!saw) return 0;
    out[u] = 0;
    return 1;
}

static inline lp_id lp_pair_effective_domain(lp_id base, const PairBinding *pair, int scoped){
    if (!scoped || !pair || !pair->active || !pair->pair[0]) return base;
    blake3_hasher hash;
    lp_id out;
    blake3_hasher_init(&hash);
    blake3_hasher_update(&hash, base.b, sizeof base.b);
    blake3_hasher_update(&hash, pair->pair, strlen(pair->pair));
    blake3_hasher_finalize(&hash, out.b, sizeof out.b);
    return out;
}

int lp_say_pair_match(const Recipe *recipe, const char *path);
int lp_say_pair_binding(const Recipe *recipe, const char *path, PairBinding *pair);
size_t lp_say_file_dependency(const Recipe *recipe, const char *path);

#endif
