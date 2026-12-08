/* Recipe JSON schedule parser, sparse edge coalescing, 4D Hilbert metric k-NN plane builder, and CLI `laplace mold`. */
#include "mold_internal.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>

typedef struct { const char *p; } JCur;

static void j_ws(JCur *c){ while (*c->p && (*c->p == ' ' || *c->p == '\t' || *c->p == '\r' || *c->p == '\n')) c->p++; }

static int hex_val(char ch){
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static int j_str(JCur *c, char *out, size_t cap){
    j_ws(c);
    if (*c->p != '"') return 0;
    c->p++;
    size_t n = 0;
    while (*c->p && *c->p != '"') {
        char ch = *c->p++;
        if (ch == '\\' && *c->p) {
            char e = *c->p++;
            if (e == 'u' && c->p[0] && c->p[1] && c->p[2] && c->p[3]) {
                int h0 = hex_val(c->p[0]), h1 = hex_val(c->p[1]), h2 = hex_val(c->p[2]), h3 = hex_val(c->p[3]);
                if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
                    uint32_t cp = (uint32_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                    c->p += 4;
                    if (cp >= 0xD800u && cp <= 0xDBFFu && c->p[0] == '\\' && c->p[1] == 'u' &&
                        c->p[2] && c->p[3] && c->p[4] && c->p[5]) {
                        int l0 = hex_val(c->p[2]), l1 = hex_val(c->p[3]), l2 = hex_val(c->p[4]), l3 = hex_val(c->p[5]);
                        if (l0 >= 0 && l1 >= 0 && l2 >= 0 && l3 >= 0) {
                            uint32_t lo = (uint32_t)((l0 << 12) | (l1 << 8) | (l2 << 4) | l3);
                            if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                                cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                                c->p += 6;
                            }
                        }
                    }
                    uint8_t u8[4]; size_t nu8 = lp_utf8_put(cp, u8);
                    for (size_t k = 0; k < nu8; k++) if (out && n + 1 < cap) out[n++] = (char)u8[k];
                    continue;
                }
            }
            if (e == 'n') ch = '\n';
            else if (e == 't') ch = '\t';
            else if (e == 'r') ch = '\r';
            else ch = e;
        }
        if (out && n + 1 < cap) out[n++] = ch;
    }
    if (*c->p == '"') c->p++;
    if (out && cap) out[n] = 0;
    return 1;
}

static int j_num(JCur *c, double *out){
    j_ws(c);
    char *end = NULL;
    double v = strtod(c->p, &end);
    if (end == c->p) return 0;
    c->p = end;
    if (out) *out = v;
    return 1;
}

static int j_bool(JCur *c, int *out){
    j_ws(c);
    if (!strncmp(c->p, "true", 4)) { c->p += 4; if (out) *out = 1; return 1; }
    if (!strncmp(c->p, "false", 5)) { c->p += 5; if (out) *out = 0; return 1; }
    return 0;
}

static void j_skip(JCur *c){
    j_ws(c);
    char ch = *c->p;
    if (!ch) return;
    if (ch == '"') { j_str(c, NULL, 0); return; }
    if (ch == '{') {
        c->p++;
        while (*c->p) {
            j_ws(c);
            if (*c->p == '}') { c->p++; return; }
            if (!j_str(c, NULL, 0)) { c->p++; continue; }
            j_ws(c); if (*c->p == ':') c->p++;
            j_skip(c);
            j_ws(c); if (*c->p == ',') c->p++;
        }
        return;
    }
    if (ch == '[') {
        c->p++;
        while (*c->p) {
            j_ws(c);
            if (*c->p == ']') { c->p++; return; }
            j_skip(c);
            j_ws(c); if (*c->p == ',') c->p++;
        }
        return;
    }
    while (*c->p && *c->p != ',' && *c->p != '}' && *c->p != ']' && !isspace((unsigned char)*c->p)) c->p++;
}

size_t lp_mold_schedule_add_plane(RecipeSchedule *rs, LpMoldPlaneKind kind, const char *subtype){
    char tag[96];
    const char *sub = (subtype && *subtype) ? subtype : "";
    if (kind == LP_MOLD_PLANE_TRAJECTORY) snprintf(tag, sizeof tag, "trajectory");
    else if (kind == LP_MOLD_PLANE_UNARY) snprintf(tag, sizeof tag, "unary");
    else if (kind == LP_MOLD_PLANE_METRIC) snprintf(tag, sizeof tag, "metric:%s", *sub ? sub : "angular");
    else snprintf(tag, sizeof tag, "relation:%s", *sub ? sub : "*");

    for (size_t i = 0; i < rs->n_planes; i++) {
        if (rs->planes[i].kind == kind && strcmp(rs->planes[i].tag, tag) == 0) return i;
    }
    if (rs->n_planes >= MAX_MOLD_PLANES) return 0;
    size_t idx = rs->n_planes++;
    PlaneDef *pd = &rs->planes[idx];
    memset(pd, 0, sizeof *pd);
    pd->kind = kind;
    snprintf(pd->tag, sizeof pd->tag, "%s", tag);
    snprintf(pd->subtype, sizeof pd->subtype, "%s", sub);
    if (kind == LP_MOLD_PLANE_RELATION &&
        (!strcmp(sub, "antonym") || !strcmp(sub, "ANTONYM") || !strcmp(sub, "IS_ANTONYM_OF") ||
         !strcmp(sub, "opposite") || !strcmp(sub, "contradicts")))
        pd->is_inhibitory = 1;
    return idx;
}

static size_t parse_op_object(JCur *c, RecipeSchedule *rs, int is_lm_head){
    char op[64] = "", rtype[64] = "", metric[64] = "", scoring[32] = "";
    double max_out = 0.0;
    j_ws(c);
    if (*c->p == '{') {
        c->p++;
        while (*c->p) {
            j_ws(c);
            if (*c->p == '}') { c->p++; break; }
            char k[64] = "";
            if (!j_str(c, k, sizeof k)) { j_skip(c); continue; }
            j_ws(c); if (*c->p == ':') c->p++;
            j_ws(c);
            if (!strcmp(k, "op")) j_str(c, op, sizeof op);
            else if (!strcmp(k, "type") || !strcmp(k, "relation") || !strcmp(k, "predicate")) j_str(c, rtype, sizeof rtype);
            else if (!strcmp(k, "metric")) j_str(c, metric, sizeof metric);
            else if (!strcmp(k, "scoring")) j_str(c, scoring, sizeof scoring);
            else if (!strcmp(k, "max_outside_probability")) j_num(c, &max_out);
            else j_skip(c);
            j_ws(c); if (*c->p == ',') c->p++;
        }
    } else {
        j_skip(c);
    }

    if (is_lm_head) {
        if (!strcmp(scoring, "set")) rs->lm_head_set_mode = 1;
        if (max_out > 0.0 && max_out < 1.0) rs->lm_head_max_outside_prob = max_out;
    }

    if (!strcmp(op, "relation") || !strcmp(op, "highway") || !strcmp(op, "couple")) {
        return lp_mold_schedule_add_plane(rs, LP_MOLD_PLANE_RELATION, *rtype ? rtype : "*");
    }
    if (!strcmp(op, "metric") || !strcmp(op, "frechet") || !strcmp(op, "angular") || !strcmp(op, "hausdorff")) {
        const char *m = *metric ? metric : (!strcmp(op, "metric") ? "angular" : op);
        return lp_mold_schedule_add_plane(rs, LP_MOLD_PLANE_METRIC, m);
    }
    if (!strcmp(op, "unary") || !strcmp(op, "standing") || !strcmp(op, "consensus") || !strcmp(op, "ffn") || !strcmp(op, "swiglu")) {
        return lp_mold_schedule_add_plane(rs, LP_MOLD_PLANE_UNARY, "unary");
    }
    return lp_mold_schedule_add_plane(rs, LP_MOLD_PLANE_TRAJECTORY, "trajectory");
}

void lp_mold_parse_recipe(const char *json, RecipeSchedule *rs){
    memset(rs, 0, sizeof *rs);
    rs->vocab_hops = 2;
    rs->vocab_fanout = 64;
    if (!json || !*json) return;
    JCur c = { json };
    j_ws(&c);
    if (*c.p != '{') return;
    c.p++;
    while (*c.p) {
        j_ws(&c);
        if (*c.p == '}') { c.p++; break; }
        char k[64] = "";
        if (!j_str(&c, k, sizeof k)) { j_skip(&c); continue; }
        j_ws(&c); if (*c.p == ':') c.p++;
        j_ws(&c);
        if (!strcmp(k, "name")) {
            j_str(&c, rs->name, sizeof rs->name);
        } else if (!strcmp(k, "hidden_size")) {
            double v = 0; if (j_num(&c, &v) && v > 0) rs->hidden_dim = (uint32_t)v; else j_skip(&c);
        } else if (!strcmp(k, "num_layers")) {
            double v = 0; if (j_num(&c, &v) && v > 0) rs->n_layers = (uint32_t)v; else j_skip(&c);
        } else if (!strcmp(k, "intermediate_size")) {
            double v = 0; if (j_num(&c, &v) && v > 0) rs->ffn_dim = (uint32_t)v; else j_skip(&c);
        } else if (!strcmp(k, "tie_embeddings")) {
            int b = 0; if (j_bool(&c, &b)) rs->tied_embeddings = b; else j_skip(&c);
        } else if (!strcmp(k, "lm_head")) {
            rs->lm_head_plane = parse_op_object(&c, rs, 1);
        } else if (!strcmp(k, "vocab") && *c.p == '{') {
            c.p++;
            while (*c.p) {
                j_ws(&c);
                if (*c.p == '}') { c.p++; break; }
                char vk[64] = "";
                if (!j_str(&c, vk, sizeof vk)) { j_skip(&c); continue; }
                j_ws(&c); if (*c.p == ':') c.p++;
                j_ws(&c);
                if (!strcmp(vk, "size")) {
                    double v = 0; if (j_num(&c, &v) && v > 0) rs->vocab_size = (uint32_t)v; else j_skip(&c);
                } else if (!strcmp(vk, "hops")) {
                    double v = 0; if (j_num(&c, &v) && v > 0) rs->vocab_hops = (int)v; else j_skip(&c);
                } else if (!strcmp(vk, "fanout")) {
                    double v = 0; if (j_num(&c, &v) && v > 0) rs->vocab_fanout = (int)v; else j_skip(&c);
                } else if (!strcmp(vk, "seeds") && *c.p == '[') {
                    c.p++;
                    while (*c.p) {
                        j_ws(&c);
                        if (*c.p == ']') { c.p++; break; }
                        char sv[96] = "";
                        if (j_str(&c, sv, sizeof sv) && *sv && rs->n_seeds < MAX_MOLD_SEEDS)
                            snprintf(rs->seeds[rs->n_seeds++], 96, "%s", sv);
                        else j_skip(&c);
                        j_ws(&c); if (*c.p == ',') c.p++;
                    }
                } else {
                    j_skip(&c);
                }
                j_ws(&c); if (*c.p == ',') c.p++;
            }
        } else if (!strcmp(k, "layers") && *c.p == '[') {
            c.p++;
            size_t li = 0;
            while (*c.p) {
                j_ws(&c);
                if (*c.p == ']') { c.p++; break; }
                if (*c.p == '{' && li < MAX_MOLD_LAYERS) {
                    c.p++;
                    size_t nkv = 1, nh = 0;
                    size_t ffn_p = 0;
                    int has_ffn = 0;
                    while (*c.p) {
                        j_ws(&c);
                        if (*c.p == '}') { c.p++; break; }
                        char lk[64] = "";
                        if (!j_str(&c, lk, sizeof lk)) { j_skip(&c); continue; }
                        j_ws(&c); if (*c.p == ':') c.p++;
                        j_ws(&c);
                        if (!strcmp(lk, "kv_heads")) {
                            double v = 1; if (j_num(&c, &v) && v >= 1) nkv = (size_t)v; else j_skip(&c);
                        } else if (!strcmp(lk, "ffn")) {
                            ffn_p = parse_op_object(&c, rs, 0);
                            has_ffn = 1;
                        } else if (!strcmp(lk, "heads") && *c.p == '[') {
                            c.p++;
                            while (*c.p) {
                                j_ws(&c);
                                if (*c.p == ']') { c.p++; break; }
                                size_t hp = parse_op_object(&c, rs, 0);
                                if (nh < MAX_MOLD_HEADS) rs->layer_heads[li][nh++] = hp;
                                j_ws(&c); if (*c.p == ',') c.p++;
                            }
                        } else {
                            j_skip(&c);
                        }
                        j_ws(&c); if (*c.p == ',') c.p++;
                    }
                    if (!has_ffn) ffn_p = lp_mold_schedule_add_plane(rs, LP_MOLD_PLANE_UNARY, "unary");
                    rs->layer_nheads[li] = nh;
                    rs->layer_nkv[li] = nkv;
                    rs->layer_ffn[li] = ffn_p;
                    if (li == 0 && nh > 0) {
                        rs->n_heads = (uint32_t)nh;
                        rs->n_kv_heads = (uint32_t)nkv;
                    }
                    li++;
                    rs->has_explicit_layers = 1;
                } else {
                    j_skip(&c);
                }
                j_ws(&c); if (*c.p == ',') c.p++;
            }
            if (li > 0) rs->n_layers = (uint32_t)li;
        } else {
            j_skip(&c);
        }
        j_ws(&c); if (*c.p == ',') c.p++;
    }
}

void lp_mold_eb_push_full(EdgeBuf *eb, int r, int c, double w, const lp_id *claim_id,
                          const char *wit, const char *lin){
    if (!isfinite(w) || w == 0.0) return;
    if (eb->n == eb->cap) {
        eb->cap = eb->cap ? eb->cap * 2u : 256u;
        eb->rows = xrealloc(eb->rows, sizeof(int) * eb->cap);
        eb->cols = xrealloc(eb->cols, sizeof(int) * eb->cap);
        eb->weights = xrealloc(eb->weights, sizeof(double) * eb->cap);
        eb->witnesses = xrealloc(eb->witnesses, sizeof(char *) * eb->cap);
        eb->lineages = xrealloc(eb->lineages, sizeof(char *) * eb->cap);
        eb->claim_ids = xrealloc(eb->claim_ids, sizeof(lp_id) * eb->cap);
    }
    eb->rows[eb->n] = r;
    eb->cols[eb->n] = c;
    eb->weights[eb->n] = w;
    eb->witnesses[eb->n] = wit ? strdup(wit) : NULL;
    eb->lineages[eb->n] = lin ? strdup(lin) : NULL;
    if (claim_id) eb->claim_ids[eb->n] = *claim_id;
    else memset(&eb->claim_ids[eb->n], 0, sizeof(lp_id));
    eb->n++;
}

void lp_mold_eb_push(EdgeBuf *eb, int r, int c, double w, const lp_id *claim_id, const char *wit){
    lp_mold_eb_push_full(eb, r, c, w, claim_id, wit, NULL);
}

typedef struct {
    int    r, c;
    double w;
    char  *wit;
    char  *lin;
    lp_id  cid;
} CoalesceItem;

static int cmp_opt_str(const char *a, const char *b){
    if (!a && !b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    return strcmp(a, b);
}

static int cmp_coalesce_item(const void *a, const void *b){
    const CoalesceItem *x = a, *y = b;
    if (x->r != y->r) return x->r < y->r ? -1 : 1;
    if (x->c != y->c) return x->c < y->c ? -1 : 1;
    int sc = cmp_opt_str(x->lin, y->lin);
    if (sc != 0) return sc;
    sc = cmp_opt_str(x->wit, y->wit);
    if (sc != 0) return sc;
    return lp_id_cmp(&x->cid, &y->cid);
}

void lp_mold_eb_coalesce(EdgeBuf *eb){
    if (!eb || eb->n <= 1u) return;
    CoalesceItem *items = malloc(sizeof(CoalesceItem) * eb->n);
    for (size_t i = 0; i < eb->n; i++) {
        items[i] = (CoalesceItem){
            .r = eb->rows[i], .c = eb->cols[i], .w = eb->weights[i],
            .wit = eb->witnesses[i], .lin = eb->lineages[i], .cid = eb->claim_ids[i]
        };
    }
    lp_sort(items, eb->n, sizeof(CoalesceItem), cmp_coalesce_item);

    size_t out = 0;
    for (size_t i = 0; i < eb->n; i++) {
        if (out > 0 &&
            items[out - 1u].r == items[i].r &&
            items[out - 1u].c == items[i].c &&
            cmp_opt_str(items[out - 1u].lin, items[i].lin) == 0 &&
            cmp_opt_str(items[out - 1u].wit, items[i].wit) == 0 &&
            lp_id_eq(&items[out - 1u].cid, &items[i].cid)) {
            items[out - 1u].w += items[i].w;
            free(items[i].wit);
            free(items[i].lin);
        } else {
            items[out++] = items[i];
        }
    }

    size_t kept = 0;
    for (size_t i = 0; i < out; i++) {
        if (!isfinite(items[i].w) || items[i].w == 0.0) {
            free(items[i].wit);
            free(items[i].lin);
            continue;
        }
        eb->rows[kept] = items[i].r;
        eb->cols[kept] = items[i].c;
        eb->weights[kept] = items[i].w;
        eb->witnesses[kept] = items[i].wit;
        eb->lineages[kept] = items[i].lin;
        eb->claim_ids[kept] = items[i].cid;
        kept++;
    }
    eb->n = kept;
    free(items);
}

void lp_mold_eb_free(EdgeBuf *eb){
    if (!eb) return;
    for (size_t i = 0; i < eb->n; i++) {
        free(eb->witnesses[i]);
        free(eb->lineages[i]);
    }
    free(eb->rows); free(eb->cols); free(eb->weights);
    free(eb->witnesses); free(eb->lineages); free(eb->claim_ids);
    memset(eb, 0, sizeof *eb);
}

size_t lp_mold_resolve_relation_predicates(lp_text *tx, const char *subtype, lp_id out[8]){
    static const struct { const char *alias; const char *preds[4]; } MAP[] = {
        { "IS_A",           { "hypernym", "instance_hypernym", "IS_A", NULL } },
        { "HYPERNYM",       { "hypernym", "instance_hypernym", NULL, NULL } },
        { "IS_SYNONYM_OF",  { "synonym", "similar", "also", "IS_SYNONYM_OF" } },
        { "HAS_PART",       { "meronym", "holonym", "mero_part", "holo_part" } },
        { "HAS_DEFINITION", { "definition", "skos:definition", "definition of the synset", "HAS_DEFINITION" } },
        { "ANTONYM",        { "antonym", "opposite", "excludes", NULL } },
        { "IS_ANTONYM_OF",  { "antonym", "opposite", "excludes", NULL } }
    };
    if (!subtype || !*subtype || !strcmp(subtype, "*")) return 0;
    size_t n = 0;
    for (size_t i = 0; i < sizeof MAP / sizeof MAP[0]; i++) {
        if (!strcmp(subtype, MAP[i].alias)) {
            for (int k = 0; k < 4 && MAP[i].preds[k] && n < 8; k++) {
                out[n++] = lp_text_decompose(tx, (const uint8_t *)MAP[i].preds[k], strlen(MAP[i].preds[k]), NULL, NULL).id;
            }
            return n;
        }
    }
    out[0] = lp_text_decompose(tx, (const uint8_t *)subtype, strlen(subtype), NULL, NULL).id;
    return 1;
}

int lp_mold_is_valid_vocab_entity(const lp_tier0_record *t0, const lp_highway *hw, const lp_id *id){
    int64_t cp = lp_tier0_codepoint(t0, id);
    if (cp >= 0) {
        if (!u_isalnum((UChar32)cp)) return 0;
    }
    if (hw && lp_highway_contains(hw, id)) return 0;
    return 1;
}

int lp_mold_is_separator_entity(const lp_tier0_record *t0, const lp_id *id){
    int64_t cp = lp_tier0_codepoint(t0, id);
    return cp >= 0 && u_isUWhiteSpace((UChar32)cp);
}

int lp_mold_is_refused_predicate(const Firmware *fw, int has_fw, const lp_id *pred){
    if (!has_fw) return 0;
    for (int i = 0; i < fw->nrefuse_predicate; i++) {
        if (lp_id_eq(pred, &fw->id.refuse[i])) return 1;
    }
    return 0;
}

double lp_mold_signed_claim_conductance(const lp_rating *r, double fw_k, int force_inhibitory){
    if (r->rating < LP_GLICKO_RATING) {
        lp_rating mir = { 2.0 * LP_GLICKO_RATING - r->rating, r->deviation, r->volatility };
        return -lp_confidence(&mir, fw_k);
    }
    double c = lp_confidence(r, fw_k);
    return force_inhibitory ? -c : c;
}

typedef struct { size_t idx; uint64_t hkey; } HilbSlot;
static int cmp_hilb_slot(const void *a, const void *b){
    const HilbSlot *x = a, *y = b;
    if (x->hkey != y->hkey) return x->hkey < y->hkey ? -1 : 1;
    return x->idx < y->idx ? -1 : (x->idx > y->idx ? 1 : 0);
}

void lp_mold_build_metric_plane(EdgeBuf *eb, const char *subtype, const lp_tier0_record *t0,
                                const char *const *tokens, const double *coords4d,
                                size_t seeded_count, size_t nv){
    if (nv <= seeded_count + 1u) return;
    size_t nc = nv - seeded_count;
    int use_frechet = (subtype && (!strcmp(subtype, "frechet") || !strcmp(subtype, "hausdorff")));
    int use_hausdorff = (subtype && !strcmp(subtype, "hausdorff"));

    HilbSlot *order = malloc(sizeof(HilbSlot) * nc);
    for (size_t i = 0; i < nc; i++) {
        size_t ti = seeded_count + i;
        lp_coord c;
        lp_coord_trunc(coords4d + ti * 4u, &c);
        order[i].idx = ti;
        order[i].hkey = lp_hilbert4(&c);
    }
    lp_sort(order, nc, sizeof(HilbSlot), cmp_hilb_slot);

    double **curves = NULL;
    size_t *clens = NULL;
    if (use_frechet && t0) {
        curves = calloc(nv, sizeof(double *));
        clens = calloc(nv, sizeof(size_t));
        lp_text *tx = lp_text_new(t0);
        for (size_t i = seeded_count; i < nv; i++) {
            const char *s = tokens[i] ? tokens[i] : "";
            size_t slen = strlen(s), pos = 0, m = 0, cap = 16;
            double *pts = malloc(sizeof(double) * 4u * cap);
            while (pos < slen) {
                size_t p0 = pos; uint32_t cp = 0;
                if (!lp_utf8_next((const uint8_t *)s, slen, &pos, &cp)) break;
                if (m == cap) { cap *= 2u; pts = xrealloc(pts, sizeof(double) * 4u * cap); }
                lp_ref cr = lp_text_decompose(tx, (const uint8_t *)(s + p0), pos - p0, NULL, NULL);
                lp_coord_xyzm(&cr.c, pts + m * 4u);
                m++;
            }
            if (m == 0) { memcpy(pts, coords4d + i * 4u, sizeof(double) * 4u); m = 1; }
            curves[i] = pts;
            clens[i] = m;
        }
        lp_text_free(tx);
    }

    const size_t WIN = 24u, TOPK = 6u;
    for (size_t p = 0; p < nc; p++) {
        size_t i = order[p].idx;
        size_t lo = p > WIN ? p - WIN : 0;
        size_t hi = p + WIN + 1u < nc ? p + WIN + 1u : nc;
        int best_j[8]; double best_d[8]; size_t nb = 0;
        for (size_t q = lo; q < hi; q++) {
            if (q == p) continue;
            size_t j = order[q].idx;
            double d = use_frechet && curves
                ? (use_hausdorff ? lp_hausdorff4(curves[i], clens[i], curves[j], clens[j])
                                 : lp_frechet4(curves[i], clens[i], curves[j], clens[j]))
                : lp_angle4(coords4d + i * 4u, coords4d + j * 4u);
            if (!isfinite(d) || d < 0.0) continue;
            if (nb < TOPK) {
                best_j[nb] = (int)j; best_d[nb] = d; nb++;
            } else {
                size_t worst = 0;
                for (size_t k = 1; k < nb; k++) if (best_d[k] > best_d[worst]) worst = k;
                if (d < best_d[worst]) { best_j[worst] = (int)j; best_d[worst] = d; }
            }
        }
        for (size_t k = 0; k < nb; k++) {
            double w = 1.0 / (1.0 + best_d[k]);
            lp_mold_eb_push_full(eb, (int)i, best_j[k], w, NULL, "geometry-4d", "geometry-4d");
        }
    }

    if (curves) {
        for (size_t i = seeded_count; i < nv; i++) free(curves[i]);
        free(curves); free(clens);
    }
    free(order);
}

int lp_mold_cmp_def_cand(const void *a, const void *b){
    const DefCand *x = a, *y = b;
    if (x->inlang != y->inlang) return x->inlang > y->inlang ? -1 : 1;
    if (x->w != y->w) return x->w > y->w ? -1 : 1;
    if (x->plen != y->plen) return x->plen > y->plen ? -1 : 1;
    return lp_id_cmp(&x->gloss_id, &y->gloss_id);
}

static char *slurp_mold_file(const char *path){
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    int64_t sz = os_fsize(f);
    if (sz <= 0) { fclose(f); return NULL; }
    char *b = malloc((size_t)sz + 1u);
    if (!b || fread(b, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); free(b); return NULL; }
    fclose(f);
    b[sz] = 0;
    return b;
}

int cmd_mold(int argc, char **argv){
    const char *conninfo = laplace_db();
    const char *out_path = NULL, *model_name = NULL, *recipe_arg = NULL, *fmt_str = NULL;
    uint32_t max_vocab = 0, hidden_dim = 0, n_layers = 0, n_heads = 0, n_kv_heads = 0, ffn_dim = 0;
    int f16 = 0, tied = 0;
    const char *wit_args[64];
    size_t n_wit_args = 0;

    for (int a = 1; a < argc; a++) {
        if (!strcmp(argv[a], "-d") && a + 1 < argc) conninfo = argv[++a];
        else if (!strcmp(argv[a], "-o") && a + 1 < argc) out_path = argv[++a];
        else if (!strcmp(argv[a], "--format") && a + 1 < argc) fmt_str = argv[++a];
        else if (!strcmp(argv[a], "--name") && a + 1 < argc) model_name = argv[++a];
        else if (!strcmp(argv[a], "--recipe") && a + 1 < argc) recipe_arg = argv[++a];
        else if (!strcmp(argv[a], "--vocab") && a + 1 < argc) {
            int v = atoi(argv[++a]);
            if (v <= 0) { fprintf(stderr, "laplace mold: --vocab must be positive\n"); return 2; }
            max_vocab = (uint32_t)v;
        } else if (!strcmp(argv[a], "--dim") && a + 1 < argc) {
            int v = atoi(argv[++a]);
            if (v < 0) { fprintf(stderr, "laplace mold: --dim must be non-negative\n"); return 2; }
            hidden_dim = (uint32_t)v;
        } else if (!strcmp(argv[a], "--layers") && a + 1 < argc) {
            int v = atoi(argv[++a]);
            if (v <= 0) { fprintf(stderr, "laplace mold: --layers must be positive\n"); return 2; }
            n_layers = (uint32_t)v;
        } else if (!strcmp(argv[a], "--heads") && a + 1 < argc) {
            int v = atoi(argv[++a]);
            if (v <= 0) { fprintf(stderr, "laplace mold: --heads must be positive\n"); return 2; }
            n_heads = (uint32_t)v;
        } else if (!strcmp(argv[a], "--kv-heads") && a + 1 < argc) {
            int v = atoi(argv[++a]);
            if (v <= 0) { fprintf(stderr, "laplace mold: --kv-heads must be positive\n"); return 2; }
            n_kv_heads = (uint32_t)v;
        } else if (!strcmp(argv[a], "--ffn") && a + 1 < argc) {
            int v = atoi(argv[++a]);
            if (v <= 0) { fprintf(stderr, "laplace mold: --ffn must be positive\n"); return 2; }
            ffn_dim = (uint32_t)v;
        } else if (!strcmp(argv[a], "--f16")) f16 = 1;
        else if (!strcmp(argv[a], "--tie-embeddings")) tied = 1;
        else if (!strcmp(argv[a], "--witness") && a + 1 < argc) {
            if (n_wit_args >= 64u) { fprintf(stderr, "laplace mold: too many --witness arguments\n"); return 2; }
            wit_args[n_wit_args++] = argv[++a];
        } else if (argv[a][0] != '-' && !out_path) {
            out_path = argv[a];
        } else {
            fprintf(stderr, "laplace mold: unrecognized option '%s'\n", argv[a]);
            return 2;
        }
    }

    if (!out_path || !*out_path) {
        fprintf(stderr, "usage: laplace mold [-d conninfo] [-o out.gguf] [--format gguf|safetensors] [--name model] [--recipe file_or_id] [--vocab N] [--dim D] [--layers L] [--heads H] [--kv-heads KV] [--ffn FF] [--f16] [--tie-embeddings] [--witness W ...] [out_path]\n");
        return 2;
    }

    int format = 0;
    if (fmt_str) {
        if (!strcasecmp(fmt_str, "gguf")) format = 0;
        else if (!strcasecmp(fmt_str, "safetensors")) format = 1;
        else {
            fprintf(stderr, "laplace mold: unsupported --format '%s' (expected gguf or safetensors)\n", fmt_str);
            return 2;
        }
    } else {
        size_t ol = strlen(out_path);
        if (ol > 12u && !strcasecmp(out_path + ol - 12u, ".safetensors")) format = 1;
    }

    char *recipe_file_buf = NULL;
    const char *recipe_json = NULL, *recipe_id_prefix = NULL;
    if (recipe_arg && *recipe_arg) {
        lp_id dummy_id;
        if (recipe_arg[0] == '{') {
            recipe_json = recipe_arg;
        } else if (os_exists(recipe_arg)) {
            recipe_file_buf = slurp_mold_file(recipe_arg);
            if (!recipe_file_buf) {
                fprintf(stderr, "laplace mold: failed to read recipe '%s'\n", recipe_arg);
                return 2;
            }
            recipe_json = recipe_file_buf;
        } else if (strlen(recipe_arg) == 32u && lp_id_unhex(recipe_arg, &dummy_id)) {
            recipe_id_prefix = recipe_arg;
        } else {
            fprintf(stderr, "laplace mold: recipe '%s' is neither a file, inline JSON, nor a 32-hex entity ID\n", recipe_arg);
            return 2;
        }
    }

    tier0_open(NULL);
    PGconn *pg = db_read(conninfo);

    lp_id scoped_wits[64];
    LpEngineAuthorityScope auth;
    memset(&auth, 0, sizeof auth);
    if (n_wit_args > 0) {
        Args wa = { 0 };
        PGresult *wq = db_call_try(pg, LP_SQL_WITNESSES_NAMED, &wa, NULL, 0);
        args_free(&wa);
        for (size_t i = 0; i < n_wit_args; i++) {
            int resolved = 0;
            if (strlen(wit_args[i]) == 32u && lp_id_unhex(wit_args[i], &scoped_wits[i])) {
                resolved = 1;
            } else if (wq) {
                for (int r = 0; r < PQntuples(wq); r++) {
                    const char *nm = col_str(wq, r, 4);
                    if (nm && !strcmp(nm, wit_args[i])) {
                        scoped_wits[i] = *col_id(wq, r, 0);
                        resolved = 1;
                        break;
                    }
                }
            }
            if (!resolved) {
                if (wq) PQclear(wq);
                PQfinish(pg);
                free(recipe_file_buf);
                fprintf(stderr, "laplace mold: witness '%s' not found in substrate\n", wit_args[i]);
                return 2;
            }
        }
        if (wq) PQclear(wq);
        auth.witnesses = scoped_wits;
        auth.nwitnesses = (uint32_t)n_wit_args;
        auth.scoped = 1;
        auth.capabilities = LP_CAP_READ | LP_CAP_EXPORT;
        auth.disposition = LP_DISPOSE_ALLOW;
    }

    LpEngineMoldRequest req = {
        .out_path = out_path, .model_name = model_name,
        .authority = n_wit_args > 0 ? &auth : NULL,
        .max_vocab = max_vocab, .hidden_dim = hidden_dim, .n_layers = n_layers, .n_heads = n_heads,
        .f16_weights = f16, .format = format, .n_kv_heads = n_kv_heads, .ffn_dim = ffn_dim,
        .tied_embeddings = tied, .recipe_json = recipe_json, .recipe_id_prefix = recipe_id_prefix
    };
    LpEngineMoldResponse resp;
    memset(&resp, 0, sizeof resp);
    int rc = lp_engine_mold_execute(pg, &req, &resp);
    if (rc != 0 && resp.error[0]) fprintf(stderr, "laplace mold: %s\n", resp.error);

    PQfinish(pg);
    free(recipe_file_buf);
    return rc;
}
