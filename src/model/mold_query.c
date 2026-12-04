/* Multi-Channel Recipe-Driven Substrate Extraction for Mold-a-Model (Sequence 25 / Export.md §25.2-25.7).
 * Queries physicality.path (GIN), typed attestation/consensus relations, unary properties, and 4D entity.coord/curves
 * per recipe slot; deduplicates synset/sense frontiers, coalesces sparse edges, resolves Glicko-2 Fisher witness
 * attribution across all touched claims, and exposes CLI `laplace mold`. */
#include "forward/engine_abi.h"
#include "forward/program_internal.h"
#include "codecs/codecs.h"
#include "model/model.h"
#include "laplace/highway.h"
#include "laplace/os.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>

/* ---- Minimal strict JSON cursor for laplace.recipe parsing ---- */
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

/* ---- Parsed Recipe Operator Schedule ---- */
#define MAX_MOLD_PLANES 32
#define MAX_MOLD_LAYERS 64
#define MAX_MOLD_HEADS  64
#define MAX_MOLD_SEEDS  256

typedef struct {
    LpMoldPlaneKind kind;
    char            tag[96];
    char            subtype[64];
    int             is_inhibitory;
} PlaneDef;

typedef struct {
    char     name[128];
    uint32_t hidden_dim;
    uint32_t n_layers;
    uint32_t n_heads;
    uint32_t n_kv_heads;
    uint32_t ffn_dim;
    int      tied_embeddings;
    uint32_t vocab_size;
    int      vocab_hops;
    int      vocab_fanout;
    char     seeds[MAX_MOLD_SEEDS][96];
    size_t   n_seeds;

    PlaneDef planes[MAX_MOLD_PLANES];
    size_t   n_planes;
    size_t   layer_heads[MAX_MOLD_LAYERS][MAX_MOLD_HEADS];
    size_t   layer_nheads[MAX_MOLD_LAYERS];
    size_t   layer_nkv[MAX_MOLD_LAYERS];
    size_t   layer_ffn[MAX_MOLD_LAYERS];
    size_t   lm_head_plane;
    int      lm_head_set_mode;
    double   lm_head_max_outside_prob;
    int      has_explicit_layers;
} RecipeSchedule;

static size_t schedule_add_plane(RecipeSchedule *rs, LpMoldPlaneKind kind, const char *subtype){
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
        return schedule_add_plane(rs, LP_MOLD_PLANE_RELATION, *rtype ? rtype : "*");
    }
    if (!strcmp(op, "metric") || !strcmp(op, "frechet") || !strcmp(op, "angular") || !strcmp(op, "hausdorff")) {
        const char *m = *metric ? metric : (!strcmp(op, "metric") ? "angular" : op);
        return schedule_add_plane(rs, LP_MOLD_PLANE_METRIC, m);
    }
    if (!strcmp(op, "unary") || !strcmp(op, "standing") || !strcmp(op, "consensus") || !strcmp(op, "ffn") || !strcmp(op, "swiglu")) {
        return schedule_add_plane(rs, LP_MOLD_PLANE_UNARY, "unary");
    }
    return schedule_add_plane(rs, LP_MOLD_PLANE_TRAJECTORY, "trajectory");
}

static void parse_mold_recipe(const char *json, RecipeSchedule *rs){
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
                    if (!has_ffn) ffn_p = schedule_add_plane(rs, LP_MOLD_PLANE_UNARY, "unary");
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

/* ---- Dynamic sparse edge buffer per substrate plane ---- */
typedef struct {
    int    *rows;
    int    *cols;
    double *weights;
    char  **witnesses;
    char  **lineages;
    lp_id  *claim_ids;
    size_t  n;
    size_t  cap;
    size_t  n_features;
} EdgeBuf;

static void eb_push_full(EdgeBuf *eb, int r, int c, double w, const lp_id *claim_id,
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

static void eb_push(EdgeBuf *eb, int r, int c, double w, const lp_id *claim_id, const char *wit){
    eb_push_full(eb, r, c, w, claim_id, wit, NULL);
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

/* Deterministic edge coalescing across (row, col, lineage, witness, claim_id) via lp_sort. */
static void eb_coalesce(EdgeBuf *eb){
    if (!eb || eb->n <= 1u) return;
    CoalesceItem *items = malloc(sizeof(CoalesceItem) * eb->n);
    for (size_t i = 0; i < eb->n; i++) {
        items[i] = (CoalesceItem){
            .r = eb->rows[i],
            .c = eb->cols[i],
            .w = eb->weights[i],
            .wit = eb->witnesses[i],
            .lin = eb->lineages[i],
            .cid = eb->claim_ids[i]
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

static void eb_free(EdgeBuf *eb){
    if (!eb) return;
    for (size_t i = 0; i < eb->n; i++) {
        free(eb->witnesses[i]);
        free(eb->lineages[i]);
    }
    free(eb->rows); free(eb->cols); free(eb->weights);
    free(eb->witnesses); free(eb->lineages); free(eb->claim_ids);
    memset(eb, 0, sizeof *eb);
}

/* Map semantic relation aliases onto canonical substrate predicates (pure BLAKE3). */
static size_t resolve_relation_predicates(lp_text *tx, const char *subtype, lp_id out[8]){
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

static int is_valid_vocab_entity(const lp_tier0_record *t0, const lp_highway *hw, const lp_id *id){
    int64_t cp = lp_tier0_codepoint(t0, id);
    if (cp >= 0) {
        if (!u_isalnum((UChar32)cp)) return 0;
    }
    if (hw && lp_highway_contains(hw, id)) return 0;
    return 1;
}

static int is_separator_entity(const lp_tier0_record *t0, const lp_id *id){
    int64_t cp = lp_tier0_codepoint(t0, id);
    return cp >= 0 && u_isUWhiteSpace((UChar32)cp);
}

static int is_refused_predicate(const Firmware *fw, int has_fw, const lp_id *pred){
    if (!has_fw) return 0;
    for (int i = 0; i < fw->nrefuse_predicate; i++) {
        if (lp_id_eq(pred, &fw->id.refuse[i])) return 1;
    }
    return 0;
}

/* Signed Glicko-2 claim conductance: symmetric mirror about LP_GLICKO_RATING (zero magic constants). */
static double signed_claim_conductance(const lp_rating *r, double fw_k, int force_inhibitory){
    if (r->rating < LP_GLICKO_RATING) {
        lp_rating mir = { 2.0 * LP_GLICKO_RATING - r->rating, r->deviation, r->volatility };
        return -lp_confidence(&mir, fw_k);
    }
    double c = lp_confidence(r, fw_k);
    return force_inhibitory ? -c : c;
}

/* Hilbert-windowed O(n log n + n * W) 4D metric k-NN (angular or unpacked tier0.bin Fréchet) — ZERO n x n matrix! */
typedef struct { size_t idx; uint64_t hkey; } HilbSlot;
static int cmp_hilb_slot(const void *a, const void *b){
    const HilbSlot *x = a, *y = b;
    if (x->hkey != y->hkey) return x->hkey < y->hkey ? -1 : 1;
    return x->idx < y->idx ? -1 : (x->idx > y->idx ? 1 : 0);
}

static void build_metric_plane(EdgeBuf *eb, const char *subtype, const lp_tier0_record *t0,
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
            eb_push_full(eb, (int)i, best_j[k], w, NULL, "geometry-4d", "geometry-4d");
        }
    }

    if (curves) {
        for (size_t i = seeded_count; i < nv; i++) free(curves[i]);
        free(curves); free(clens);
    }
    free(order);
}

typedef struct {
    lp_id   gloss_id;
    lp_id   claim_id;
    int     src_vidx;
    uint8_t inlang;
    uint8_t ok;
    size_t  plen;
    double  w;
} DefCand;

/* Exact lexicographic definition comparator: (inlang DESC, w DESC, plen DESC, gloss_id ASC) — zero magic scalars. */
static int cmp_def_cand(const void *a, const void *b){
    const DefCand *x = a, *y = b;
    if (x->inlang != y->inlang) return x->inlang > y->inlang ? -1 : 1;
    if (x->w != y->w) return x->w > y->w ? -1 : 1;
    if (x->plen != y->plen) return x->plen > y->plen ? -1 : 1;
    return lp_id_cmp(&x->gloss_id, &y->gloss_id);
}

typedef struct {
    char  *wit_hex;
    char  *lineage_str;
    double trust;
} WitMeta;

typedef struct {
    size_t first;
    size_t count;
} ClaimSpan;

typedef struct {
    char  *wit;
    char  *lin;
    double share; /* fraction in (0, 1], summing to 1.0 per claim */
} ClaimAttribution;

int lp_engine_mold_execute(PGconn *pg, const LpEngineMoldRequest *req, LpEngineMoldResponse *out){
    if (!pg) {
        out->status_code = 1;
        snprintf(out->error, sizeof out->error, "mold export requires live PostgreSQL substrate connection");
        return 1;
    }

    const lp_tier0_record *t0 = T0 ? T0 : lp_tier0_map(NULL);
    const lp_highway *hw = lp_highway_map(NULL);
    lp_text *tx = t0 ? lp_text_new(t0) : NULL;
    if (!tx) {
        out->status_code = 1;
        snprintf(out->error, sizeof out->error, "failed to initialize Tier-0 Unicode context");
        return 1;
    }

    char *loaded_recipe = NULL;
    const char *recipe_src = (req->recipe_json && *req->recipe_json) ? req->recipe_json : NULL;
    if (!recipe_src && req->recipe_id_prefix && *req->recipe_id_prefix) {
        lp_id rid = { { 0 } };
        if (strlen(req->recipe_id_prefix) == 32 && lp_id_unhex(req->recipe_id_prefix, &rid)) {
            Reader *rrd = reader_new(pg);
            if (rrd) {
                reader_want(rrd, &rid);
                loaded_recipe = reader_text(rrd, &rid, 65536);
                reader_free(rrd);
                if (loaded_recipe && *loaded_recipe == '{') recipe_src = loaded_recipe;
            }
        }
        if (!recipe_src) {
            free(loaded_recipe);
            lp_text_free(tx);
            out->status_code = 2;
            snprintf(out->error, sizeof out->error, "stored recipe_id_prefix '%s' not found in substrate", req->recipe_id_prefix);
            return 2;
        }
    }

    RecipeSchedule rs;
    parse_mold_recipe(recipe_src, &rs);

    uint32_t max_vocab = req->max_vocab ? req->max_vocab : (rs.vocab_size ? rs.vocab_size : 1024u);
    if (max_vocab < 16u) max_vocab = 16u;
    uint32_t n_layers = req->n_layers ? req->n_layers : (rs.n_layers ? rs.n_layers : 4u);
    uint32_t n_heads = req->n_heads ? req->n_heads : (rs.n_heads ? rs.n_heads : 4u);
    uint32_t n_kv_heads = req->n_kv_heads ? req->n_kv_heads : (rs.n_kv_heads ? rs.n_kv_heads : n_heads);
    uint32_t hidden_dim = req->hidden_dim >= 16u ? req->hidden_dim : (rs.hidden_dim >= 16u ? rs.hidden_dim : 0u);
    int auto_hidden = (hidden_dim == 0u);
    if (auto_hidden) hidden_dim = 128u;
    if ((n_heads % n_kv_heads) != 0) {
        free(loaded_recipe); lp_text_free(tx);
        out->status_code = 2;
        snprintf(out->error, sizeof out->error, "n_heads (%u) must be divisible by n_kv_heads (%u)", n_heads, n_kv_heads);
        return 2;
    }
    if ((hidden_dim % n_heads) != 0 || ((hidden_dim / n_heads) % 2u) != 0) {
        free(loaded_recipe); lp_text_free(tx);
        out->status_code = 2;
        snprintf(out->error, sizeof out->error, "hidden_dim (%u) must be divisible by 2 * n_heads (%u)", hidden_dim, n_heads);
        return 2;
    }
    uint32_t ffn_dim = req->ffn_dim ? req->ffn_dim : (rs.ffn_dim ? rs.ffn_dim : (hidden_dim * 4u));
    int tied_emb = req->tied_embeddings ? 1 : rs.tied_embeddings;

    if (!rs.has_explicit_layers) {
        size_t p_traj = schedule_add_plane(&rs, LP_MOLD_PLANE_TRAJECTORY, "trajectory");
        size_t p_ang  = schedule_add_plane(&rs, LP_MOLD_PLANE_METRIC, "angular");
        size_t p_syn  = schedule_add_plane(&rs, LP_MOLD_PLANE_RELATION, "IS_SYNONYM_OF");
        size_t p_isa  = schedule_add_plane(&rs, LP_MOLD_PLANE_RELATION, "IS_A");
        size_t p_part = schedule_add_plane(&rs, LP_MOLD_PLANE_RELATION, "HAS_PART");
        size_t p_def  = schedule_add_plane(&rs, LP_MOLD_PLANE_RELATION, "HAS_DEFINITION");
        size_t p_rel  = schedule_add_plane(&rs, LP_MOLD_PLANE_RELATION, "*");
        size_t p_uni  = schedule_add_plane(&rs, LP_MOLD_PLANE_UNARY, "unary");
        size_t p_frec = schedule_add_plane(&rs, LP_MOLD_PLANE_METRIC, "frechet");
        for (uint32_t L = 0; L < n_layers && L < MAX_MOLD_LAYERS; L++) {
            rs.layer_nheads[L] = n_heads;
            rs.layer_nkv[L] = n_kv_heads;
            for (uint32_t h = 0; h < n_heads && h < MAX_MOLD_HEADS; h++) {
                if (L == 0) {
                    size_t early[4] = { p_traj, p_ang, p_syn, p_isa };
                    rs.layer_heads[L][h] = early[h % 4];
                } else if (L + 1u == n_layers) {
                    size_t late[4] = { p_traj, p_rel, p_frec, p_def };
                    rs.layer_heads[L][h] = late[h % 4];
                } else {
                    size_t mid[4] = { p_isa, p_part, p_def, p_traj };
                    rs.layer_heads[L][h] = mid[h % 4];
                }
            }
            rs.layer_ffn[L] = (L + 1u == n_layers) ? p_traj : p_uni;
        }
        rs.lm_head_plane = p_traj;
    }

    Firmware *mold_fw = calloc(1, sizeof *mold_fw);
    char dummy_err[256] = "";
    int has_fw = (mold_fw && firmware_load_checked(NULL, FW_PULL, mold_fw, dummy_err, sizeof dummy_err) == 0 &&
                  firmware_ids_checked(mold_fw, dummy_err, sizeof dummy_err) == 0);
    if (has_fw) refuse_named(mold_fw);
    double fw_k = (has_fw && mold_fw->k > 0.0) ? mold_fw->k : 2.0;

    const lp_id *wscope = (req->authority && req->authority->scoped) ? req->authority->witnesses : NULL;
    int nwscope = (req->authority && req->authority->scoped) ? (int)req->authority->nwitnesses : 0;
    int scoped = (req->authority && req->authority->scoped) ? 1 : 0;

    /* 1. Seed Open Merkle Vocabulary (special tokens + byte fallbacks + canonical content seeds). */
    lp_idmap *vmap = lp_idmap_new();
    size_t seeded_count = (max_vocab >= 320u) ? 259u : 3u;
    char **seeded_strs = calloc(seeded_count, sizeof(char *));
    for (size_t si = 0; si < seeded_count; si++) {
        char buf[16];
        if (si == 0) snprintf(buf, sizeof buf, "<unk>");
        else if (si == 1) snprintf(buf, sizeof buf, "<s>");
        else if (si == 2) snprintf(buf, sizeof buf, "</s>");
        else snprintf(buf, sizeof buf, "<0x%02X>", (unsigned)(si - 3u));
        seeded_strs[si] = strdup(buf);
        lp_ref sr = lp_text_decompose(tx, (const uint8_t *)buf, strlen(buf), NULL, NULL);
        lp_idmap_put(vmap, &sr.id, NULL);
    }

    static const char *const DEFAULT_SEEDS[] = {
        "king", "queen", "monarch", "water", "light", "earth", "time", "science",
        "music", "city", "language", "number", "animal", "plant", "person", "energy",
        "history", "France", "Paris", "photosynthesis", "dog", "cat", "tree", "sun",
        "book", "work", "life", "world", "system", "state", "force", "mind"
    };
    size_t n_seed_in = rs.n_seeds > 0 ? rs.n_seeds : (sizeof DEFAULT_SEEDS / sizeof DEFAULT_SEEDS[0]);
    for (size_t i = 0; i < n_seed_in && lp_idmap_count(vmap) < max_vocab; i++) {
        const char *sw = rs.n_seeds > 0 ? rs.seeds[i] : DEFAULT_SEEDS[i];
        lp_ref r = lp_text_decompose(tx, (const uint8_t *)sw, strlen(sw), NULL, NULL);
        lp_idmap_put(vmap, &r.id, NULL);
    }

    /* 2. Allocate one EdgeBuf per declared substrate plane. */
    EdgeBuf *ebufs = calloc(rs.n_planes ? rs.n_planes : 1u, sizeof(EdgeBuf));
    lp_idmap *unary_feats = lp_idmap_new();
    lp_idmap *touched_claims = lp_idmap_new();
    lp_idmap *seed_langs = lp_idmap_new();

    int need_traj = 0, need_unary = 0;
    size_t traj_plane_idx = 0, unary_plane_idx = 0;
    for (size_t p = 0; p < rs.n_planes; p++) {
        if (rs.planes[p].kind == LP_MOLD_PLANE_TRAJECTORY) { need_traj = 1; traj_plane_idx = p; }
        if (rs.planes[p].kind == LP_MOLD_PLANE_UNARY) { need_unary = 1; unary_plane_idx = p; }
    }

    /* 3. Multi-hop O(log N) + O(k) GIN expansion across declared channels (trajectories + typed relations). */
    int hops = rs.vocab_hops > 0 ? rs.vocab_hops : 2;
    int fan = rs.vocab_fanout > 0 ? rs.vocab_fanout : 64;
    size_t expanded_upto = seeded_count;

    Lexicalization mold_lx;
    memset(&mold_lx, 0, sizeof mold_lx);
    int has_lx = has_fw && mold_fw->lexical[0][0] && lexicalization_of(tx, mold_fw, &mold_lx);
    lp_id synset_rel_id = lp_text_decompose(tx, (const uint8_t *)"reference", 9, NULL, NULL).id;
    lp_id synset_rel_id2 = lp_text_decompose(tx, (const uint8_t *)"synset", 6, NULL, NULL).id;
    lp_id sense_rel_id = has_lx ? mold_lx.sense : lp_text_decompose(tx, (const uint8_t *)"lexical sense", 13, NULL, NULL).id;
    lp_id def_rel_id = lp_text_decompose(tx, (const uint8_t *)"definition", 10, NULL, NULL).id;

    for (int hop = 0; hop < hops; hop++) {
        size_t cur_nv = lp_idmap_count(vmap);
        if (cur_nv <= expanded_upto) break;
        size_t batch_n = cur_nv - expanded_upto;
        if (batch_n > (size_t)DB_ID_WINDOW) batch_n = (size_t)DB_ID_WINDOW;
        const lp_id *all_keys = lp_idmap_keys(vmap);
        lp_id *bkeys = malloc(sizeof(lp_id) * batch_n);
        memcpy(bkeys, all_keys + expanded_upto, sizeof(lp_id) * batch_n);
        size_t base_vidx = expanded_upto;
        expanded_upto += batch_n;

        int any_typed_rel = 0;
        for (size_t p = 0; p < rs.n_planes; p++) {
            if (rs.planes[p].kind == LP_MOLD_PLANE_RELATION && rs.planes[p].subtype[0] && strcmp(rs.planes[p].subtype, "*") != 0)
                any_typed_rel = 1;
        }

        /* Pre-resolve word -> synset bridges once per hop, deduplicating unique synsets into uniq_syn_ids. */
        lp_id *syn_keys = NULL;
        int *syn_src_vidx = NULL;
        lp_id *syn_lang = NULL;
        double *syn_prior = NULL;
        size_t *syn_to_uniq = NULL;
        size_t n_syn = 0;
        lp_idmap *uniq_syn_map = lp_idmap_new();

        if (any_typed_rel || need_traj) {
            int ns1 = 0;
            Hold *hs1 = holds_both_scoped(pg, bkeys, (int)batch_n, &sense_rel_id, wscope, nwscope, scoped, &ns1);
            lp_idmap *uniq_sense_map = lp_idmap_new();
            size_t cap_sref = (size_t)(ns1 ? ns1 : 1);
            size_t *sref_u = malloc(sizeof(size_t) * cap_sref);
            int *sref_vidx = malloc(sizeof(int) * cap_sref);
            double *sref_conf = malloc(sizeof(double) * cap_sref);
            size_t n_sref = 0;
            Ids pts_s = { 0 };

            for (int r = 0; r < ns1; r++) {
                if (!hs1[r].claim || !hs1[r].stood) continue;
                int s = hs1[r].src;
                if (s < 0 || (size_t)s >= batch_n) continue;
                path_into(&pts_s, lp_path_of(hs1[r].path, (size_t)hs1[r].path_len));
                if (pts_s.n < 3) continue;
                int o = lp_tuple_other(pts_s.v, pts_s.n, &bkeys[s]);
                if (o < 0) continue;
                size_t uidx = lp_idmap_put(uniq_sense_map, &pts_s.v[o], NULL);
                sref_u[n_sref] = uidx;
                sref_vidx[n_sref] = (int)(base_vidx + (size_t)s);
                sref_conf[n_sref] = lp_confidence(&hs1[r].r, fw_k);
                n_sref++;
            }
            holds_free(hs1, ns1);

            size_t n_uniq_senses = lp_idmap_count(uniq_sense_map);
            if (n_uniq_senses > 0) {
                const lp_id *uniq_sense_ids = lp_idmap_keys(uniq_sense_map);
                long long *sense_uses = calloc(n_uniq_senses, sizeof(long long));
                for (size_t o = 0; o < n_uniq_senses; o += (size_t)DB_ID_WINDOW) {
                    size_t chunk = n_uniq_senses - o < (size_t)DB_ID_WINDOW ? n_uniq_senses - o : (size_t)DB_ID_WINDOW;
                    Args ga = { 0 };
                    arg_ids(&ga, uniq_sense_ids + o, chunk);
                    PGresult *gq = db_call_try(pg, LP_SQL_ATTESTATION_GAMES, &ga, NULL, 0);
                    args_free(&ga);
                    if (gq) {
                        for (int j = 0; j < PQntuples(gq); j++) {
                            int ent = (int)col_i64(gq, j, 0) - 1;
                            long long v = (long long)col_i64(gq, j, 1);
                            if (ent >= 0 && (size_t)ent < chunk && v > sense_uses[o + (size_t)ent])
                                sense_uses[o + (size_t)ent] = v;
                        }
                        PQclear(gq);
                    }
                }

                int nps0 = 0;
                Hold *sp0 = paths_of(pg, uniq_sense_ids, (int)n_uniq_senses, &nps0);
                int ns2 = 0;
                Hold *hs2 = holds_both_scoped(pg, uniq_sense_ids, (int)n_uniq_senses, &synset_rel_id, wscope, nwscope, scoped, &ns2);
                if (ns2 == 0) {
                    holds_free(hs2, ns2);
                    hs2 = holds_both_scoped(pg, uniq_sense_ids, (int)n_uniq_senses, &synset_rel_id2, wscope, nwscope, scoped, &ns2);
                }

                size_t cap_syn = (size_t)(nps0 + ns2) * 2u + 8u;
                syn_keys = malloc(sizeof(lp_id) * cap_syn);
                syn_src_vidx = malloc(sizeof(int) * cap_syn);
                syn_lang = calloc(cap_syn, sizeof(lp_id));
                syn_prior = calloc(cap_syn, sizeof(double));
                syn_to_uniq = malloc(sizeof(size_t) * cap_syn);

                for (int r = 0; r < nps0; r++) {
                    int su = sp0[r].src;
                    if (su < 0 || (size_t)su >= n_uniq_senses) continue;
                    path_into(&pts_s, lp_path_of(sp0[r].path, (size_t)sp0[r].path_len));
                    if (pts_s.n < 3) continue;
                    if (hop == 0 && (!hw || lp_highway_contains(hw, &pts_s.v[1]))) {
                        lp_idmap_put(seed_langs, &pts_s.v[1], NULL);
                    }
                    if (hop > 0 && lp_idmap_count(seed_langs) > 0 && lp_idmap_find(seed_langs, &pts_s.v[1]) < 0)
                        continue;
                    const lp_id *cid = &pts_s.v[pts_s.n - 1];
                    for (size_t sr = 0; sr < n_sref; sr++) {
                        if (sref_u[sr] != (size_t)su) continue;
                        int sv = sref_vidx[sr];
                        double pr = sref_conf[sr] * (1.0 + log1p((double)sense_uses[su]));
                        int found_at = -1;
                        for (size_t k = 0; k < n_syn; k++) {
                            if (syn_src_vidx[k] == sv && lp_id_eq(&syn_keys[k], cid)) { found_at = (int)k; break; }
                        }
                        if (found_at >= 0) {
                            if (pr > syn_prior[found_at]) { syn_prior[found_at] = pr; syn_lang[found_at] = pts_s.v[1]; }
                        } else {
                            if (n_syn == cap_syn) {
                                cap_syn *= 2u;
                                syn_keys = xrealloc(syn_keys, sizeof(lp_id) * cap_syn);
                                syn_src_vidx = xrealloc(syn_src_vidx, sizeof(int) * cap_syn);
                                syn_lang = xrealloc(syn_lang, sizeof(lp_id) * cap_syn);
                                syn_prior = xrealloc(syn_prior, sizeof(double) * cap_syn);
                                syn_to_uniq = xrealloc(syn_to_uniq, sizeof(size_t) * cap_syn);
                            }
                            syn_keys[n_syn] = *cid;
                            syn_src_vidx[n_syn] = sv;
                            syn_lang[n_syn] = pts_s.v[1];
                            syn_prior[n_syn] = pr;
                            syn_to_uniq[n_syn] = lp_idmap_put(uniq_syn_map, cid, NULL);
                            n_syn++;
                        }
                    }
                }
                holds_free(sp0, nps0);

                for (int r = 0; r < ns2; r++) {
                    if (!hs2[r].claim || !hs2[r].stood) continue;
                    int su = hs2[r].src;
                    if (su < 0 || (size_t)su >= n_uniq_senses) continue;
                    path_into(&pts_s, lp_path_of(hs2[r].path, (size_t)hs2[r].path_len));
                    if (pts_s.n < 3) continue;
                    int o = lp_tuple_other(pts_s.v, pts_s.n, &uniq_sense_ids[su]);
                    if (o < 0) continue;
                    for (size_t sr = 0; sr < n_sref; sr++) {
                        if (sref_u[sr] != (size_t)su) continue;
                        int sv = sref_vidx[sr];
                        double pr = sref_conf[sr] * (1.0 + log1p((double)sense_uses[su]));
                        int dup = 0;
                        for (size_t k = 0; k < n_syn; k++) {
                            if (syn_src_vidx[k] == sv && lp_id_eq(&syn_keys[k], &pts_s.v[o])) { dup = 1; break; }
                        }
                        if (!dup) {
                            if (n_syn == cap_syn) {
                                cap_syn *= 2u;
                                syn_keys = xrealloc(syn_keys, sizeof(lp_id) * cap_syn);
                                syn_src_vidx = xrealloc(syn_src_vidx, sizeof(int) * cap_syn);
                                syn_lang = xrealloc(syn_lang, sizeof(lp_id) * cap_syn);
                                syn_prior = xrealloc(syn_prior, sizeof(double) * cap_syn);
                                syn_to_uniq = xrealloc(syn_to_uniq, sizeof(size_t) * cap_syn);
                            }
                            syn_keys[n_syn] = pts_s.v[o];
                            syn_src_vidx[n_syn] = sv;
                            memset(&syn_lang[n_syn], 0, sizeof(lp_id));
                            syn_prior[n_syn] = pr;
                            syn_to_uniq[n_syn] = lp_idmap_put(uniq_syn_map, &pts_s.v[o], NULL);
                            n_syn++;
                        }
                    }
                }
                holds_free(hs2, ns2);
                free(sense_uses);

                /* Modulate each synset's prior by zero-heap GIN connectivity over deduplicated uniq_syn_ids. */
                size_t n_uniq_syn = lp_idmap_count(uniq_syn_map);
                if (n_uniq_syn > 0) {
                    const lp_id *uniq_syn_ids = lp_idmap_keys(uniq_syn_map);
                    double *uniq_boost = malloc(sizeof(double) * n_uniq_syn);
                    for (size_t u = 0; u < n_uniq_syn; u++) uniq_boost[u] = 1.0;
                    int nsdf = 0;
                    LpSalienceRow *sdf = salience_df_of(pg, uniq_syn_ids, (int)n_uniq_syn, &nsdf);
                    for (int r = 0; r < nsdf; r++) {
                        int64_t ui = lp_idmap_find(uniq_syn_map, &sdf[r].id);
                        if (ui >= 0 && sdf[r].df > 0) {
                            uniq_boost[ui] = 1.0 + log1p((double)sdf[r].df);
                        }
                    }
                    for (size_t k = 0; k < n_syn; k++) syn_prior[k] *= uniq_boost[syn_to_uniq[k]];
                    free(uniq_boost);
                    free(sdf);
                }
            }
            lp_vec_free(&pts_s);
            lp_idmap_free(uniq_sense_map);
            free(sref_u); free(sref_vidx); free(sref_conf);
        }

        size_t n_uniq_syn = lp_idmap_count(uniq_syn_map);
        const lp_id *uniq_syn_ids = n_uniq_syn > 0 ? lp_idmap_keys(uniq_syn_map) : NULL;

        /* 3a. Query attested gloss/definition trajectories + physicality.path observations + GIN forward suffix. */
        if (need_traj) {
            if (hop == 0 && n_uniq_syn > 0) {
                int ndef = 0;
                Hold *dh = holds_both_scoped(pg, uniq_syn_ids, (int)n_uniq_syn, &def_rel_id, wscope, nwscope, scoped, &ndef);
                size_t cap_dobj = (size_t)(ndef ? ndef : 1) * 2u + 8u;
                lp_id *def_objs = malloc(sizeof(lp_id) * cap_dobj);
                int *def_src = malloc(sizeof(int) * cap_dobj);
                lp_id *def_want_lang = calloc(cap_dobj, sizeof(lp_id));
                double *def_w = malloc(sizeof(double) * cap_dobj);
                lp_id *def_cl = malloc(sizeof(lp_id) * cap_dobj);
                size_t n_dobj = 0;
                Ids dpts = { 0 };

                for (int r = 0; r < ndef; r++) {
                    if (!dh[r].claim || !dh[r].stood) continue;
                    int us = dh[r].src;
                    if (us < 0 || (size_t)us >= n_uniq_syn) continue;
                    path_into(&dpts, lp_path_of(dh[r].path, (size_t)dh[r].path_len));
                    if (dpts.n < 3) continue;
                    int o = lp_tuple_other(dpts.v, dpts.n, &uniq_syn_ids[us]);
                    if (o < 0) continue;
                    double conf = lp_confidence(&dh[r].r, fw_k);
                    for (size_t k = 0; k < n_syn; k++) {
                        if (syn_to_uniq[k] != (size_t)us) continue;
                        if (n_dobj == cap_dobj) {
                            cap_dobj *= 2u;
                            def_objs = xrealloc(def_objs, sizeof(lp_id) * cap_dobj);
                            def_src = xrealloc(def_src, sizeof(int) * cap_dobj);
                            def_want_lang = xrealloc(def_want_lang, sizeof(lp_id) * cap_dobj);
                            def_w = xrealloc(def_w, sizeof(double) * cap_dobj);
                            def_cl = xrealloc(def_cl, sizeof(lp_id) * cap_dobj);
                        }
                        def_objs[n_dobj] = dpts.v[o];
                        def_src[n_dobj] = syn_src_vidx[k];
                        def_want_lang[n_dobj] = syn_lang[k];
                        def_w[n_dobj] = syn_prior[k] * conf;
                        def_cl[n_dobj] = dh[r].entity;
                        n_dobj++;
                    }
                }
                holds_free(dh, ndef);

                if (n_dobj > 0) {
                    uint8_t *def_inlang = calloc(n_dobj, 1);
                    size_t n_sl = lp_idmap_count(seed_langs);
                    if (n_sl == 0) {
                        memset(def_inlang, 1, n_dobj);
                    } else {
                        lp_id lang_rel = lp_text_decompose(tx, (const uint8_t *)"language", 8, NULL, NULL).id;
                        const lp_id *sl_keys = lp_idmap_keys(seed_langs);
                        size_t max_sl = n_sl < 8u ? n_sl : 8u;
                        lp_id *lq_ids = malloc(sizeof(lp_id) * n_dobj * max_sl * 2u);
                        size_t *lq_idx = malloc(sizeof(size_t) * n_dobj * max_sl * 2u);
                        uint8_t *lq_exact = malloc(n_dobj * max_sl * 2u);
                        size_t nlq = 0;
                        for (size_t di = 0; di < n_dobj; di++) {
                            for (size_t yi = 0; yi < max_sl; yi++) {
                                uint8_t ex = lp_id_eq(&sl_keys[yi], &def_want_lang[di]) ? 2 : 1;
                                lp_id t1[3] = { lang_rel, sl_keys[yi], def_objs[di] };
                                lp_id_compose(t1, 3, &lq_ids[nlq]);
                                lq_idx[nlq] = di; lq_exact[nlq++] = ex;
                                lp_id t2[3] = { def_objs[di], lang_rel, sl_keys[yi] };
                                lp_id_compose(t2, 3, &lq_ids[nlq]);
                                lq_idx[nlq] = di; lq_exact[nlq++] = ex;
                            }
                        }
                        if (nlq > 0) {
                            uint8_t *lq_has = calloc(nlq, 1);
                            standings_ids_of(pg, lq_ids, (int)nlq, NULL, NULL, lq_has);
                            for (size_t k = 0; k < nlq; k++) {
                                if (lq_has[k] && lq_exact[k] > def_inlang[lq_idx[k]])
                                    def_inlang[lq_idx[k]] = lq_exact[k];
                            }
                            free(lq_has);
                        }
                        free(lq_ids); free(lq_idx); free(lq_exact);
                    }

                    lp_idmap *uniq_def_map = lp_idmap_new();
                    size_t *dobj_to_u = malloc(sizeof(size_t) * n_dobj);
                    for (size_t di = 0; di < n_dobj; di++) dobj_to_u[di] = lp_idmap_put(uniq_def_map, &def_objs[di], NULL);
                    size_t n_udef = lp_idmap_count(uniq_def_map);
                    const lp_id *udef_ids = lp_idmap_keys(uniq_def_map);

                    int npd = 0;
                    Hold *pd = paths_of(pg, udef_ids, (int)n_udef, &npd);
                    int *pd_of = malloc(sizeof(int) * n_udef);
                    for (size_t ui = 0; ui < n_udef; ui++) pd_of[ui] = -1;
                    for (int r = 0; r < npd; r++) {
                        int s = pd[r].src;
                        if (s >= 0 && (size_t)s < n_udef && pd_of[s] < 0) pd_of[s] = r;
                    }

                    DefCand *cands = calloc(n_dobj, sizeof(DefCand));
                    const lp_list *lang_list = hw ? lp_highway_list(hw, "language") : NULL;
                    for (size_t s = 0; s < n_dobj; s++) {
                        cands[s].gloss_id = def_objs[s];
                        cands[s].claim_id = def_cl[s];
                        cands[s].src_vidx = def_src[s];
                        cands[s].inlang = def_inlang[s];
                        cands[s].w = def_w[s];
                        int pr = pd_of[dobj_to_u[s]];
                        if (pr < 0) continue;
                        path_into(&dpts, lp_path_of(pd[pr].path, (size_t)pd[pr].path_len));
                        if (dpts.n == 2 && lang_list && lp_highway_slot(hw, lang_list, &dpts.v[1]) >= 0) {
                            if (n_sl == 0 || lp_idmap_find(seed_langs, &dpts.v[1]) >= 0) {
                                cands[s].gloss_id = dpts.v[0];
                                uint8_t lm = lp_id_eq(&dpts.v[1], &def_want_lang[s]) ? 2 : 1;
                                if (lm > cands[s].inlang) cands[s].inlang = lm;
                                cands[s].ok = 1;
                                cands[s].plen = 1;
                            }
                        } else if (dpts.n >= 2 && cands[s].inlang > 0) {
                            cands[s].ok = 1;
                            cands[s].plen = dpts.n;
                        }
                    }
                    holds_free(pd, npd);
                    free(pd_of); free(dobj_to_u); lp_idmap_free(uniq_def_map);

                    lp_sort(cands, n_dobj, sizeof(DefCand), cmp_def_cand);

                    int *src_defs_added = calloc(max_vocab, sizeof(int));
                    for (size_t oi = 0; oi < n_dobj; oi++) {
                        const DefCand *dc = &cands[oi];
                        if (!dc->ok) continue;
                        if (dc->src_vidx >= 0 && (size_t)dc->src_vidx < max_vocab && src_defs_added[dc->src_vidx] >= 2)
                            continue;
                        if (dc->src_vidx >= 0 && (size_t)dc->src_vidx < max_vocab) src_defs_added[dc->src_vidx]++;
                        double dw = dc->w;
                        int64_t di = lp_idmap_find(vmap, &dc->gloss_id);
                        if (di < 0 && lp_idmap_count(vmap) < max_vocab)
                            di = (int64_t)lp_idmap_put(vmap, &dc->gloss_id, NULL);
                        if (di >= 0 && dc->src_vidx >= 0 && dc->src_vidx != (int)di) {
                            eb_push(&ebufs[traj_plane_idx], dc->src_vidx, (int)di, dw, &dc->claim_id, NULL);
                            eb_push(&ebufs[traj_plane_idx], (int)di, 2, dw, &dc->claim_id, NULL);
                            lp_idmap_put(touched_claims, &dc->claim_id, NULL);
                        }
                    }
                    free(cands); free(src_defs_added); free(def_inlang);
                }
                lp_vec_free(&dpts);
                free(def_objs); free(def_src); free(def_want_lang); free(def_w); free(def_cl);
            }

            /* 3a-1. Query physicality.path observations/usages/examples (GIN kinds=2) with dynamic path buffers. */
            int traj_fan = fan < 2048 ? 2048 : fan;
            int *hub = calloc(batch_n * 2u, sizeof(int));
            int nh = 0;
            Hold *h = holds_capped_scoped(pg, bkeys, (int)batch_n, traj_fan, 0, 2, wscope, nwscope, scoped, hub, &nh);
            Ids pts = { 0 };
            Ids words = { 0 };
            for (int r = 0; r < nh; r++) {
                if (h[r].claim || lp_is_internal_metadata_path(tx, h[r].path, (size_t)h[r].path_len)) continue;
                lp_path pp = lp_path_of(h[r].path, (size_t)h[r].path_len);
                if (pp.n < 2u) continue;

                int has_schema = 0;
                for (size_t k = 0; k < pp.n && !has_schema; k++) {
                    uint32_t said = lp_path_said(pp, k);
                    if (said == LP_SAID_CLAIM || said == LP_SAID_TUPLE || said == LP_SAID_METADATA || said == LP_SAID_RECORD) {
                        has_schema = 1;
                        break;
                    }
                    lp_id vid = lp_path_id(pp, k);
                    if (is_refused_predicate(mold_fw, has_fw, &vid)) has_schema = 1;
                    if (hw && lp_highway_contains(hw, &vid)) has_schema = 1;
                }
                if (has_schema) continue;

                size_t nv_p = lp_path_ids(h[r].path, (size_t)h[r].path_len, NULL, 0);
                if (nv_p < 2u) continue;
                lp_vec_reserve(&pts, nv_p);
                nv_p = lp_path_ids(h[r].path, (size_t)h[r].path_len, pts.v, nv_p);
                words.n = 0;
                for (size_t k = 0; k < nv_p; k++) {
                    if (is_valid_vocab_entity(t0, hw, &pts.v[k])) lp_push(&words, pts.v[k]);
                }
                for (size_t k = 0; k + 1u < words.n; k++) {
                    if (lp_id_eq(&words.v[k], &words.v[k + 1u])) continue;
                    int64_t i0 = lp_idmap_find(vmap, &words.v[k]);
                    if (i0 < 0 && lp_idmap_count(vmap) < max_vocab) i0 = (int64_t)lp_idmap_put(vmap, &words.v[k], NULL);
                    int64_t i1 = lp_idmap_find(vmap, &words.v[k + 1u]);
                    if (i1 < 0 && lp_idmap_count(vmap) < max_vocab) i1 = (int64_t)lp_idmap_put(vmap, &words.v[k + 1u], NULL);
                    if (i0 >= 0 && i1 >= 0) {
                        eb_push(&ebufs[traj_plane_idx], (int)i0, (int)i1, 1.0, &h[r].entity, NULL);
                        if (k + 2u < words.n && !lp_id_eq(&words.v[k], &words.v[k + 2u])) {
                            int64_t i2 = lp_idmap_find(vmap, &words.v[k + 2u]);
                            if (i2 >= 0) eb_push(&ebufs[traj_plane_idx], (int)i0, (int)i2, 0.5, &h[r].entity, NULL);
                        }
                    }
                }
            }
            lp_vec_free(&words);
            lp_vec_free(&pts);
            holds_free(h, nh);
            free(hub);

            /* 3a-2. Direct GIN next-token continuations via LP_SQL_FORWARD_SUFFIX(_SCOPED) starting at n = 1
             * ([bkeys[sk]] for direct single-token transitions across all scripts) and stepping structurally across
             * observed whitespace separator vertices ([bkeys[sk], sep_id]) when present in lossless physicality.path. */
            for (size_t sk = 0; sk < batch_n; sk++) {
                Args fa = { 0 };
                arg_ids(&fa, &bkeys[sk], 1u);
                arg_i64(&fa, (int64_t)traj_fan);
                if (scoped) arg_ids(&fa, wscope, (size_t)nwscope);
                PGresult *fq = db_call_try(pg, scoped ? LP_SQL_FORWARD_SUFFIX_SCOPED : LP_SQL_FORWARD_SUFFIX, &fa, NULL, 0);
                args_free(&fa);
                if (!fq) continue;

                int64_t i0 = (int64_t)(base_vidx + sk);
                Ids seps = { 0 };
                int fnr = PQntuples(fq);
                for (int r = 0; r < fnr; r++) {
                    if (PQgetisnull(fq, r, 2)) continue;
                    const lp_id *nxt = col_id(fq, r, 2);
                    int64_t times = col_i64(fq, r, 3);
                    if (times <= 0 || !nxt) continue;
                    if (is_valid_vocab_entity(t0, hw, nxt)) {
                        int64_t i1 = lp_idmap_find(vmap, nxt);
                        if (i1 < 0 && lp_idmap_count(vmap) < max_vocab) i1 = (int64_t)lp_idmap_put(vmap, nxt, NULL);
                        if (i1 >= 0 && i0 != i1) {
                            eb_push_full(&ebufs[traj_plane_idx], (int)i0, (int)i1, log1p((double)times), NULL, "trajectory", "trajectory");
                        }
                    } else if (is_separator_entity(t0, nxt)) {
                        int seen_sep = 0;
                        for (size_t z = 0; z < seps.n; z++) if (lp_id_eq(&seps.v[z], nxt)) { seen_sep = 1; break; }
                        if (!seen_sep) lp_push(&seps, *nxt);
                    }
                }
                PQclear(fq);

                for (size_t z = 0; z < seps.n; z++) {
                    lp_id pair2[2] = { bkeys[sk], seps.v[z] };
                    Args sa = { 0 };
                    arg_ids(&sa, pair2, 2u);
                    arg_i64(&sa, (int64_t)traj_fan);
                    if (scoped) arg_ids(&sa, wscope, (size_t)nwscope);
                    PGresult *sq = db_call_try(pg, scoped ? LP_SQL_FORWARD_SUFFIX_SCOPED : LP_SQL_FORWARD_SUFFIX, &sa, NULL, 0);
                    args_free(&sa);
                    if (!sq) continue;
                    int snr = PQntuples(sq);
                    for (int r = 0; r < snr; r++) {
                        int32_t si_col = col_i32(sq, r, 0);
                        if (si_col != 1 || PQgetisnull(sq, r, 2)) continue;
                        const lp_id *nxt = col_id(sq, r, 2);
                        int64_t times = col_i64(sq, r, 3);
                        if (times <= 0 || !nxt || !is_valid_vocab_entity(t0, hw, nxt)) continue;
                        int64_t i1 = lp_idmap_find(vmap, nxt);
                        if (i1 < 0 && lp_idmap_count(vmap) < max_vocab) i1 = (int64_t)lp_idmap_put(vmap, nxt, NULL);
                        if (i1 >= 0 && i0 != i1) {
                            eb_push_full(&ebufs[traj_plane_idx], (int)i0, (int)i1, log1p((double)times), NULL, "trajectory", "trajectory");
                        }
                    }
                    PQclear(sq);
                }
                lp_vec_free(&seps);
            }
        }

        /* 3b. Query each declared RELATION plane using 2-key GIN holds_both_scoped (over bkeys + deduplicated uniq_syn_ids). */
        for (size_t p = 0; p < rs.n_planes; p++) {
            if (rs.planes[p].kind != LP_MOLD_PLANE_RELATION) continue;
            lp_id preds[8];
            size_t npreds = resolve_relation_predicates(tx, rs.planes[p].subtype, preds);
            Ids pts = { 0 };
            if (npreds > 0) {
                for (size_t pi = 0; pi < npreds; pi++) {
                    int nh = 0;
                    Hold *h = holds_both_scoped(pg, bkeys, (int)batch_n, &preds[pi], wscope, nwscope, scoped, &nh);
                    for (int r = 0; r < nh; r++) {
                        if (!h[r].claim || !h[r].stood) continue;
                        int s = h[r].src;
                        if (s < 0 || (size_t)s >= batch_n) continue;
                        path_into(&pts, lp_path_of(h[r].path, (size_t)h[r].path_len));
                        if (pts.n < 3) continue;
                        int other = lp_tuple_other(pts.v, pts.n, &bkeys[s]);
                        if (other < 0 || lp_id_eq(&pts.v[other], &bkeys[s])) continue;
                        if (!is_valid_vocab_entity(t0, hw, &pts.v[other])) continue;

                        double w = signed_claim_conductance(&h[r].r, fw_k, rs.planes[p].is_inhibitory);
                        int64_t i0 = (int64_t)(base_vidx + (size_t)s);
                        int64_t i1 = lp_idmap_find(vmap, &pts.v[other]);
                        if (i1 < 0 && lp_idmap_count(vmap) < max_vocab) i1 = (int64_t)lp_idmap_put(vmap, &pts.v[other], NULL);
                        if (i1 >= 0 && i0 != i1) {
                            eb_push(&ebufs[p], (int)i0, (int)i1, w, &h[r].entity, NULL);
                            lp_idmap_put(touched_claims, &h[r].entity, NULL);
                        }
                    }
                    holds_free(h, nh);

                    /* 2-hop concept/synset bridge over deduplicated uniq_syn_ids. */
                    if (n_uniq_syn > 0) {
                        int nsh = 0;
                        Hold *sh = holds_both_scoped(pg, uniq_syn_ids, (int)n_uniq_syn, &preds[pi], wscope, nwscope, scoped, &nsh);
                        lp_idmap *uniq_tgt_map = lp_idmap_new();
                        size_t cap_tsyn = (size_t)(nsh ? nsh : 1) * 2u + 8u;
                        size_t *tgt_u = malloc(sizeof(size_t) * cap_tsyn);
                        int *tgt_src = malloc(sizeof(int) * cap_tsyn);
                        double *tgt_w = malloc(sizeof(double) * cap_tsyn);
                        lp_id *tgt_cl = malloc(sizeof(lp_id) * cap_tsyn);
                        size_t n_tsyn = 0;

                        for (int r = 0; r < nsh; r++) {
                            if (!sh[r].claim || !sh[r].stood) continue;
                            int us = sh[r].src;
                            if (us < 0 || (size_t)us >= n_uniq_syn) continue;
                            path_into(&pts, lp_path_of(sh[r].path, (size_t)sh[r].path_len));
                            if (pts.n < 3) continue;
                            if (!lp_id_eq(&pts.v[0], &uniq_syn_ids[us])) continue;
                            const lp_id *tgt = &pts.v[pts.n - 1];
                            if (lp_id_eq(tgt, &uniq_syn_ids[us])) continue;
                            double w = signed_claim_conductance(&sh[r].r, fw_k, rs.planes[p].is_inhibitory);

                            if (hw && lp_highway_contains(hw, tgt)) {
                                size_t ut = lp_idmap_put(uniq_tgt_map, tgt, NULL);
                                for (size_t k = 0; k < n_syn; k++) {
                                    if (syn_to_uniq[k] != (size_t)us) continue;
                                    if (n_tsyn == cap_tsyn) {
                                        cap_tsyn *= 2u;
                                        tgt_u = xrealloc(tgt_u, sizeof(size_t) * cap_tsyn);
                                        tgt_src = xrealloc(tgt_src, sizeof(int) * cap_tsyn);
                                        tgt_w = xrealloc(tgt_w, sizeof(double) * cap_tsyn);
                                        tgt_cl = xrealloc(tgt_cl, sizeof(lp_id) * cap_tsyn);
                                    }
                                    tgt_u[n_tsyn] = ut;
                                    tgt_src[n_tsyn] = syn_src_vidx[k];
                                    tgt_w[n_tsyn] = w;
                                    tgt_cl[n_tsyn] = sh[r].entity;
                                    n_tsyn++;
                                }
                            } else if (is_valid_vocab_entity(t0, hw, tgt)) {
                                int64_t i1 = lp_idmap_find(vmap, tgt);
                                if (i1 < 0 && lp_idmap_count(vmap) < max_vocab) i1 = (int64_t)lp_idmap_put(vmap, tgt, NULL);
                                if (i1 >= 0) {
                                    for (size_t k = 0; k < n_syn; k++) {
                                        if (syn_to_uniq[k] != (size_t)us) continue;
                                        int i0 = syn_src_vidx[k];
                                        if (i0 != (int)i1) {
                                            eb_push(&ebufs[p], i0, (int)i1, w, &sh[r].entity, NULL);
                                            lp_idmap_put(touched_claims, &sh[r].entity, NULL);
                                        }
                                    }
                                }
                            }
                        }
                        holds_free(sh, nsh);

                        size_t n_utgt = lp_idmap_count(uniq_tgt_map);
                        if (n_utgt > 0) {
                            const lp_id *utgt_ids = lp_idmap_keys(uniq_tgt_map);
                            int nhb = 0;
                            int *thub = calloc(n_utgt * 2u, sizeof(int));
                            Hold *hb = holds_capped_scoped(pg, utgt_ids, (int)n_utgt, 32, 0, 3,
                                                           wscope, nwscope, scoped, thub, &nhb);
                            free(thub);
                            for (int r = 0; r < nhb; r++) {
                                int uts = hb[r].src;
                                if (uts < 0 || (size_t)uts >= n_utgt) continue;
                                path_into(&pts, lp_path_of(hb[r].path, (size_t)hb[r].path_len));
                                if (pts.n != 3 || !lp_id_eq(&pts.v[2], &utgt_ids[uts])) continue;
                                if (lp_idmap_count(seed_langs) > 0 && lp_idmap_find(seed_langs, &pts.v[1]) < 0) continue;
                                const lp_id *lemma = &pts.v[0];
                                if (!is_valid_vocab_entity(t0, hw, lemma)) continue;
                                int64_t i1 = lp_idmap_find(vmap, lemma);
                                if (i1 < 0 && lp_idmap_count(vmap) < max_vocab) i1 = (int64_t)lp_idmap_put(vmap, lemma, NULL);
                                if (i1 < 0) continue;
                                for (size_t ts = 0; ts < n_tsyn; ts++) {
                                    if (tgt_u[ts] != (size_t)uts) continue;
                                    int i0 = tgt_src[ts];
                                    if (i0 != (int)i1) {
                                        eb_push(&ebufs[p], i0, (int)i1, tgt_w[ts], &tgt_cl[ts], NULL);
                                        lp_idmap_put(touched_claims, &tgt_cl[ts], NULL);
                                    }
                                }
                            }
                            holds_free(hb, nhb);

                            int nbk = 0;
                            Hold *bk = holds_both_scoped(pg, utgt_ids, (int)n_utgt, &synset_rel_id, wscope, nwscope, scoped, &nbk);
                            if (nbk == 0) {
                                holds_free(bk, nbk);
                                bk = holds_both_scoped(pg, utgt_ids, (int)n_utgt, &synset_rel_id2, wscope, nwscope, scoped, &nbk);
                            }
                            lp_idmap *uniq_bks_map = lp_idmap_new();
                            size_t cap_bks = (size_t)(nbk ? nbk : 1);
                            size_t *bks_u = malloc(sizeof(size_t) * cap_bks);
                            int *bks_utgt = malloc(sizeof(int) * cap_bks);
                            size_t n_bks = 0;
                            for (int r = 0; r < nbk; r++) {
                                if (!bk[r].claim || !bk[r].stood) continue;
                                int uts = bk[r].src;
                                if (uts < 0 || (size_t)uts >= n_utgt) continue;
                                path_into(&pts, lp_path_of(bk[r].path, (size_t)bk[r].path_len));
                                if (pts.n < 3) continue;
                                int o = lp_tuple_other(pts.v, pts.n, &utgt_ids[uts]);
                                if (o < 0) continue;
                                bks_u[n_bks] = lp_idmap_put(uniq_bks_map, &pts.v[o], NULL);
                                bks_utgt[n_bks] = uts;
                                n_bks++;
                            }
                            holds_free(bk, nbk);

                            size_t n_ubks = lp_idmap_count(uniq_bks_map);
                            if (n_ubks > 0) {
                                int nps = 0;
                                Hold *sp = paths_of(pg, lp_idmap_keys(uniq_bks_map), (int)n_ubks, &nps);
                                for (int r = 0; r < nps; r++) {
                                    int ubs = sp[r].src;
                                    if (ubs < 0 || (size_t)ubs >= n_ubks) continue;
                                    path_into(&pts, lp_path_of(sp[r].path, (size_t)sp[r].path_len));
                                    if (pts.n < 2) continue;
                                    const lp_id *lemma = &pts.v[0];
                                    if (!is_valid_vocab_entity(t0, hw, lemma)) continue;
                                    int64_t i1 = lp_idmap_find(vmap, lemma);
                                    if (i1 < 0 && lp_idmap_count(vmap) < max_vocab) i1 = (int64_t)lp_idmap_put(vmap, lemma, NULL);
                                    if (i1 < 0) continue;
                                    for (size_t bi = 0; bi < n_bks; bi++) {
                                        if (bks_u[bi] != (size_t)ubs) continue;
                                        size_t uts = (size_t)bks_utgt[bi];
                                        for (size_t ts = 0; ts < n_tsyn; ts++) {
                                            if (tgt_u[ts] != uts) continue;
                                            int i0 = tgt_src[ts];
                                            if (i0 != (int)i1) {
                                                eb_push(&ebufs[p], i0, (int)i1, tgt_w[ts], &tgt_cl[ts], NULL);
                                                lp_idmap_put(touched_claims, &tgt_cl[ts], NULL);
                                            }
                                        }
                                    }
                                }
                                holds_free(sp, nps);
                            }
                            lp_idmap_free(uniq_bks_map);
                            free(bks_u); free(bks_utgt);
                        }
                        lp_idmap_free(uniq_tgt_map);
                        free(tgt_u); free(tgt_src); free(tgt_w); free(tgt_cl);
                    }
                }
            } else {
                int *hub = calloc(batch_n * 2u, sizeof(int));
                int nh = 0;
                Hold *h = holds_capped_scoped(pg, bkeys, (int)batch_n, fan, 0, 1, wscope, nwscope, scoped, hub, &nh);
                for (int r = 0; r < nh; r++) {
                    if (!h[r].claim || !h[r].stood) continue;
                    int s = h[r].src;
                    if (s < 0 || (size_t)s >= batch_n) continue;
                    if (lp_is_internal_metadata_path(tx, h[r].path, (size_t)h[r].path_len)) continue;
                    path_into(&pts, lp_path_of(h[r].path, (size_t)h[r].path_len));
                    if (pts.n < 2) continue;
                    if (pts.n >= 3 && is_refused_predicate(mold_fw, has_fw, &pts.v[1])) continue;
                    int other = lp_tuple_other(pts.v, pts.n, &bkeys[s]);
                    if (other < 0 || lp_id_eq(&pts.v[other], &bkeys[s])) continue;

                    double w = signed_claim_conductance(&h[r].r, fw_k, 0);
                    int64_t i0 = (int64_t)(base_vidx + (size_t)s);
                    if (pts.n == 2 || (hw && lp_highway_bank_of(hw, &pts.v[other], NULL))) {
                        if (need_unary) {
                            size_t fidx = lp_idmap_put(unary_feats, &pts.v[other], NULL);
                            eb_push(&ebufs[unary_plane_idx], (int)i0, (int)fidx, w, &h[r].entity, NULL);
                            lp_idmap_put(touched_claims, &h[r].entity, NULL);
                        }
                        continue;
                    }
                    if (!is_valid_vocab_entity(t0, hw, &pts.v[other])) continue;
                    int64_t i1 = lp_idmap_find(vmap, &pts.v[other]);
                    if (i1 < 0 && lp_idmap_count(vmap) < max_vocab) i1 = (int64_t)lp_idmap_put(vmap, &pts.v[other], NULL);
                    if (i1 >= 0 && i0 != i1) {
                        eb_push(&ebufs[p], (int)i0, (int)i1, w, &h[r].entity, NULL);
                        lp_idmap_put(touched_claims, &h[r].entity, NULL);
                    }
                }
                holds_free(h, nh);
                free(hub);
            }
            lp_vec_free(&pts);
        }

        /* 3c. Dedicated UNARY pass if no wildcard RELATION plane already populated unary_feats. */
        if (need_unary && ebufs[unary_plane_idx].n == 0) {
            int *hub = calloc(batch_n * 2u, sizeof(int));
            int nh = 0;
            Hold *h = holds_capped_scoped(pg, bkeys, (int)batch_n, fan, 0, 1, wscope, nwscope, scoped, hub, &nh);
            Ids pts = { 0 };
            for (int r = 0; r < nh; r++) {
                if (!h[r].claim || !h[r].stood) continue;
                int s = h[r].src;
                if (s < 0 || (size_t)s >= batch_n) continue;
                path_into(&pts, lp_path_of(h[r].path, (size_t)h[r].path_len));
                if (pts.n < 2) continue;
                int other = lp_tuple_other(pts.v, pts.n, &bkeys[s]);
                if (other < 0 || lp_id_eq(&pts.v[other], &bkeys[s])) continue;
                double w = signed_claim_conductance(&h[r].r, fw_k, 0);
                size_t fidx = lp_idmap_put(unary_feats, &pts.v[other], NULL);
                eb_push(&ebufs[unary_plane_idx], (int)(base_vidx + (size_t)s), (int)fidx, w, &h[r].entity, NULL);
                lp_idmap_put(touched_claims, &h[r].entity, NULL);
            }
            lp_vec_free(&pts);
            holds_free(h, nh);
            free(hub);
        }

        lp_idmap_free(uniq_syn_map);
        free(syn_keys); free(syn_src_vidx); free(syn_lang); free(syn_prior); free(syn_to_uniq);
        free(bkeys);
    }

    size_t nv = lp_idmap_count(vmap);
    if (nv <= seeded_count) {
        for (size_t p = 0; p < rs.n_planes; p++) eb_free(&ebufs[p]);
        free(ebufs); lp_idmap_free(unary_feats); lp_idmap_free(touched_claims); lp_idmap_free(seed_langs);
        for (size_t si = 0; si < seeded_count; si++) free(seeded_strs[si]);
        free(seeded_strs); lp_idmap_free(vmap); free(loaded_recipe); lp_text_free(tx);
        out->status_code = 1;
        snprintf(out->error, sizeof out->error, "mold export found zero vocabulary entities in scope");
        return 1;
    }

    /* 4. Batched realization of token surface strings + canonical 4D entity.coord anchors. */
    lp_id *token_ids = malloc(sizeof(lp_id) * nv);
    char **tokens = calloc(nv, sizeof(char *));
    memcpy(token_ids, lp_idmap_keys(vmap), sizeof(lp_id) * nv);
    for (size_t i = 0; i < seeded_count && i < nv; i++) tokens[i] = strdup(seeded_strs[i]);
    Reader *rd = reader_new(pg);
    if (rd) {
        if (nv > seeded_count) reader_prefetch(rd, token_ids + seeded_count, nv - seeded_count, 512);
        for (size_t i = seeded_count; i < nv; i++) tokens[i] = reader_text(rd, &token_ids[i], 512);
        reader_free(rd);
    } else {
        for (size_t i = seeded_count; i < nv; i++) { tokens[i] = malloc(33); lp_id_hex(&token_ids[i], tokens[i]); }
    }

    double *coords4d = calloc(nv * 4u, sizeof(double));
    uint8_t *has_c = calloc(nv, 1);
    coords_of(pg, token_ids, (int)nv, coords4d, has_c);
    for (size_t i = 0; i < nv; i++) {
        if (!has_c[i]) {
            const char *ts = tokens[i] ? tokens[i] : "";
            lp_ref tr = lp_text_decompose(tx, (const uint8_t *)ts, strlen(ts), NULL, NULL);
            lp_coord_xyzm(&tr.c, coords4d + i * 4u);
        }
    }
    free(has_c);

    /* 5. Build any declared 4D METRIC planes (angular / frechet / hausdorff) in O(n log n + n*W). */
    for (size_t p = 0; p < rs.n_planes; p++) {
        if (rs.planes[p].kind == LP_MOLD_PLANE_METRIC) {
            build_metric_plane(&ebufs[p], rs.planes[p].subtype, t0, (const char *const *)tokens, coords4d, seeded_count, nv);
        }
        if (rs.planes[p].kind == LP_MOLD_PLANE_UNARY) {
            ebufs[p].n_features = lp_idmap_count(unary_feats);
        }
    }

    /* 6. Resolve witness trunks, causal lineages, and Glicko-2 Fisher information across ALL touched claims,
     * then coalesce duplicate edges per plane via eb_coalesce(). */
    size_t n_tc = lp_idmap_count(touched_claims);
    if (n_tc > 0) {
        lp_idmap *wmeta_map = lp_idmap_sized(sizeof(WitMeta));
        {
            Args wa = { 0 };
            PGresult *wq = db_call_try(pg, LP_SQL_WITNESSES_NAMED, &wa, NULL, 0);
            args_free(&wa);
            if (wq) {
                for (int r = 0; r < PQntuples(wq); r++) {
                    const lp_id *wid = col_id(wq, r, 0);
                    double wtrust = col_f64(wq, r, 1);
                    char whex[33], lhex[33];
                    lp_id_hex(wid, whex);
                    if (!PQgetisnull(wq, r, 2)) lp_id_hex(col_id(wq, r, 2), lhex);
                    else memcpy(lhex, whex, 33);
                    const char *wname = col_str(wq, r, 4);
                    bool fresh = false;
                    WitMeta *wm = lp_idmap_get(wmeta_map, wid, &fresh);
                    if (fresh) {
                        wm->wit_hex = strdup((wname && *wname) ? wname : whex);
                        wm->lineage_str = strdup(lhex);
                        wm->trust = wtrust;
                    }
                }
                PQclear(wq);
            }
        }

        lp_idmap *c2span = lp_idmap_sized(sizeof(ClaimSpan));
        ClaimAttribution *cattrs = NULL;
        size_t n_cattrs = 0, cap_cattrs = 0;
        const lp_id *tc_keys = lp_idmap_keys(touched_claims);

        for (size_t off = 0; off < n_tc; off += (size_t)DB_ID_WINDOW) {
            size_t chunk = n_tc - off < (size_t)DB_ID_WINDOW ? n_tc - off : (size_t)DB_ID_WINDOW;
            int natt = 0;
            Attested *att = attested(pg, tc_keys + off, (int)chunk, &natt, NULL);
            if (!att || natt <= 0) { free(att); continue; }

            int i = 0;
            while (i < natt) {
                lp_id cid = att[i].claim;
                int j = i;
                while (j < natt && lp_id_eq(&att[j].claim, &cid)) j++;

                size_t kcap = (size_t)(j - i);
                lp_series_entry *sent = malloc(sizeof(lp_series_entry) * kcap);
                lp_id *wtrunk = malloc(sizeof(lp_id) * kcap);
                size_t nk = 0;

                for (int r = i; r < j; r++) {
                    if (!att[r].witness) continue;
                    if (scoped) {
                        int in_scope = 0;
                        for (int wi = 0; wi < nwscope && !in_scope; wi++)
                            in_scope = lp_id_eq(&att[r].trunk, &wscope[wi]);
                        if (!in_scope) continue;
                    }
                    lp_id dep_root = att[r].trunk;
                    WitMeta *wm = lp_idmap_lookup(wmeta_map, &att[r].trunk);
                    if (wm && wm->lineage_str && strlen(wm->lineage_str) == 32u)
                        (void)lp_id_unhex(wm->lineage_str, &dep_root);
                    lp_series_entry se;
                    if (lp_series_attested(dep_root, (double)att[r].games, att[r].score, att[r].trust, &se)) {
                        wtrunk[nk] = att[r].trunk;
                        sent[nk++] = se;
                    }
                }

                if (nk > 0) {
                    lp_rating prior = lp_rating_stock();
                    lp_standing st_out;
                    lp_series_information *infos = malloc(sizeof(lp_series_information) * nk);
                    size_t ninfo = 0;
                    bool eval_ok = lp_series_evaluate(&prior, sent, nk, &st_out, infos, nk, &ninfo);

                    double info_sum = 0.0;
                    if (eval_ok) {
                        for (size_t z = 0; z < ninfo; z++) if (infos[z].information > 0.0) info_sum += infos[z].information;
                    }

                    size_t span_first = n_cattrs;
                    if (eval_ok && info_sum > 0.0) {
                        for (size_t z = 0; z < ninfo; z++) {
                            if (!(infos[z].information > 0.0)) continue;
                            /* Find representative witness trunk for this dependence root */
                            lp_id rep_w = infos[z].dependence_root;
                            for (size_t q = 0; q < nk; q++) {
                                if (lp_id_eq(&sent[q].dependence_root, &infos[z].dependence_root)) {
                                    rep_w = wtrunk[q];
                                    break;
                                }
                            }
                            WitMeta *wm = lp_idmap_lookup(wmeta_map, &rep_w);
                            char whex[33], lhex[33];
                            lp_id_hex(&rep_w, whex);
                            lp_id_hex(&infos[z].dependence_root, lhex);
                            if (n_cattrs == cap_cattrs) {
                                cap_cattrs = cap_cattrs ? cap_cattrs * 2u : 256u;
                                cattrs = xrealloc(cattrs, sizeof(ClaimAttribution) * cap_cattrs);
                            }
                            cattrs[n_cattrs++] = (ClaimAttribution){
                                .wit = strdup(wm ? wm->wit_hex : whex),
                                .lin = strdup(wm ? wm->lineage_str : lhex),
                                .share = infos[z].information / info_sum
                            };
                        }
                    } else {
                        WitMeta *wm = lp_idmap_lookup(wmeta_map, &wtrunk[0]);
                        char whex[33], lhex[33];
                        lp_id_hex(&wtrunk[0], whex);
                        lp_id_hex(&sent[0].dependence_root, lhex);
                        if (n_cattrs == cap_cattrs) {
                            cap_cattrs = cap_cattrs ? cap_cattrs * 2u : 256u;
                            cattrs = xrealloc(cattrs, sizeof(ClaimAttribution) * cap_cattrs);
                        }
                        cattrs[n_cattrs++] = (ClaimAttribution){
                            .wit = strdup(wm ? wm->wit_hex : whex),
                            .lin = strdup(wm ? wm->lineage_str : lhex),
                            .share = 1.0
                        };
                    }
                    size_t span_cnt = n_cattrs - span_first;
                    if (span_cnt > 0) {
                        bool fresh = false;
                        ClaimSpan *sp = lp_idmap_get(c2span, &cid, &fresh);
                        if (fresh) *sp = (ClaimSpan){ span_first, span_cnt };
                    }
                    free(infos);
                }
                free(sent); free(wtrunk);
                i = j;
            }
            free(att);
        }

        static const lp_id zero_id = { { 0 } };
        for (size_t p = 0; p < rs.n_planes; p++) {
            size_t orig_n = ebufs[p].n;
            for (size_t e = 0; e < orig_n; e++) {
                if (ebufs[p].witnesses[e] || lp_id_eq(&ebufs[p].claim_ids[e], &zero_id)) continue;
                ClaimSpan *sp = lp_idmap_lookup(c2span, &ebufs[p].claim_ids[e]);
                if (!sp || sp->count == 0) continue;
                double base_w = ebufs[p].weights[e];
                lp_id cid = ebufs[p].claim_ids[e];
                int r0 = ebufs[p].rows[e], c0 = ebufs[p].cols[e];
                const ClaimAttribution *a0 = &cattrs[sp->first];
                ebufs[p].weights[e] = base_w * a0->share;
                ebufs[p].witnesses[e] = strdup(a0->wit);
                ebufs[p].lineages[e] = strdup(a0->lin);
                for (size_t k = 1; k < sp->count; k++) {
                    const ClaimAttribution *ak = &cattrs[sp->first + k];
                    eb_push_full(&ebufs[p], r0, c0, base_w * ak->share, &cid, ak->wit, ak->lin);
                }
            }
        }

        for (size_t i = 0; i < n_cattrs; i++) { free(cattrs[i].wit); free(cattrs[i].lin); }
        free(cattrs);
        lp_idmap_free(c2span);
        for (size_t i = 0; i < lp_idmap_count(wmeta_map); i++) {
            WitMeta *wm = lp_idmap_at(wmeta_map, i);
            free(wm->wit_hex); free(wm->lineage_str);
        }
        lp_idmap_free(wmeta_map);
    }

    size_t total_edges = 0;
    for (size_t p = 0; p < rs.n_planes; p++) {
        eb_coalesce(&ebufs[p]);
        total_edges += ebufs[p].n;
    }
    if (total_edges == 0) {
        for (size_t p = 0; p < rs.n_planes; p++) eb_free(&ebufs[p]);
        free(ebufs); lp_idmap_free(unary_feats); lp_idmap_free(touched_claims); lp_idmap_free(seed_langs);
        for (size_t i = 0; i < nv; i++) free(tokens[i]);
        free(tokens); free(token_ids); free(coords4d);
        for (size_t si = 0; si < seeded_count; si++) free(seeded_strs[si]);
        free(seeded_strs); lp_idmap_free(vmap); free(loaded_recipe); lp_text_free(tx);
        out->status_code = 1;
        snprintf(out->error, sizeof out->error, "mold export found zero substrate edges across %zu planes in scope", rs.n_planes);
        return 1;
    }

    /* 7. Assemble LpMoldPlane[] and LpMoldLayerSpec[] and call lp_mold_export(). */
    LpMoldPlane *mplanes = calloc(rs.n_planes, sizeof(LpMoldPlane));
    for (size_t p = 0; p < rs.n_planes; p++) {
        mplanes[p].kind = rs.planes[p].kind;
        mplanes[p].tag = rs.planes[p].tag;
        mplanes[p].n_edges = ebufs[p].n;
        mplanes[p].rows = ebufs[p].rows;
        mplanes[p].cols = ebufs[p].cols;
        mplanes[p].weights = ebufs[p].weights;
        mplanes[p].witnesses = (const char **)ebufs[p].witnesses;
        mplanes[p].lineages = (const char **)ebufs[p].lineages;
        mplanes[p].n_features = ebufs[p].n_features;
    }

    LpMoldLayerSpec *mlayers = calloc(n_layers, sizeof(LpMoldLayerSpec));
    for (uint32_t L = 0; L < n_layers; L++) {
        size_t srcL = L < MAX_MOLD_LAYERS ? L : (MAX_MOLD_LAYERS - 1u);
        mlayers[L].n_heads = n_heads;
        mlayers[L].n_kv_heads = n_kv_heads;
        mlayers[L].head_planes = rs.layer_heads[srcL];
        mlayers[L].ffn_plane = rs.layer_ffn[srcL];
    }

    if (auto_hidden) {
        size_t active_n = nv > seeded_count ? (nv - seeded_count) : 64u;
        uint32_t align = n_heads * 2u;
        if (align < 8u) align = 8u;
        uint32_t want_d = (uint32_t)(((active_n + align - 1u) / align) * align);
        if (want_d < 64u) want_d = 64u;
        if (want_d > (uint32_t)nv) want_d = (uint32_t)((nv / align) * align);
        if (want_d < align) want_d = align;
        hidden_dim = want_d;
        if (!req->ffn_dim && !rs.ffn_dim) ffn_dim = hidden_dim * 4u;
    }

    const char *mname = (req->model_name && *req->model_name) ? req->model_name : (rs.name[0] ? rs.name : "laplace-molded");
    LpMoldSpec spec = {
        .name = mname,
        .out_path = req->out_path,
        .n_vocab = nv,
        .tokens = (const char **)tokens,
        .token_ids = token_ids,
        .coords4d = coords4d,
        .bos_id = 1,
        .eos_id = nv > 2 ? 2 : 0,
        .hidden_dim = hidden_dim,
        .n_layers = n_layers,
        .n_heads = n_heads,
        .n_kv_heads = n_kv_heads,
        .ffn_dim = ffn_dim,
        .rms_eps = 1e-5,
        .rope_base = 10000.0,
        .f16_weights = req->f16_weights,
        .format = req->format,
        .tied_embeddings = tied_emb,
        .n_planes = rs.n_planes,
        .planes = mplanes,
        .layer_specs = mlayers,
        .lm_head_plane = rs.lm_head_plane,
        .lm_head_set_mode = rs.lm_head_set_mode,
        .lm_head_max_outside_prob = rs.lm_head_max_outside_prob
    };

    int rc = lp_mold_export(&spec);

    free(mlayers);
    free(mplanes);
    for (size_t p = 0; p < rs.n_planes; p++) eb_free(&ebufs[p]);
    free(ebufs);
    lp_idmap_free(unary_feats);
    lp_idmap_free(touched_claims);
    lp_idmap_free(seed_langs);
    for (size_t i = 0; i < nv; i++) free(tokens[i]);
    free(tokens); free(token_ids); free(coords4d);
    for (size_t si = 0; si < seeded_count; si++) free(seeded_strs[si]);
    free(seeded_strs);
    lp_idmap_free(vmap);
    free(loaded_recipe);
    free(mold_fw);
    lp_text_free(tx);

    out->status_code = rc;
    out->n_vocab = (uint32_t)nv;
    out->n_edges = (uint32_t)total_edges;
    out->hidden_dim = hidden_dim;
    out->raw_weight_bytes_retained = 0;
    snprintf(out->out_path, sizeof out->out_path, "%s", req->out_path);
    if (rc) snprintf(out->error, sizeof out->error, "lp_mold_export failed (rc=%d)", rc);
    return rc;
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

/* CLI entry point: `laplace mold` */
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
        .out_path = out_path,
        .model_name = model_name,
        .authority = n_wit_args > 0 ? &auth : NULL,
        .max_vocab = max_vocab,
        .hidden_dim = hidden_dim,
        .n_layers = n_layers,
        .n_heads = n_heads,
        .f16_weights = f16,
        .format = format,
        .n_kv_heads = n_kv_heads,
        .ffn_dim = ffn_dim,
        .tied_embeddings = tied,
        .recipe_json = recipe_json,
        .recipe_id_prefix = recipe_id_prefix
    };
    LpEngineMoldResponse resp;
    memset(&resp, 0, sizeof resp);
    int rc = lp_engine_mold_execute(pg, &req, &resp);
    if (rc != 0 && resp.error[0]) fprintf(stderr, "laplace mold: %s\n", resp.error);

    PQfinish(pg);
    free(recipe_file_buf);
    return rc;
}
