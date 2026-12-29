/* Recipe JSON schedule parser, sparse edge coalescing, 4D Hilbert metric k-NN plane builder, and CLI `laplace mold`. */
#include "mold_internal.h"
#include "db/handle_path.h"
#include "mold_profile.h"
#include <limits.h>
#include "laplace/json.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>

static void j_copy_str(const lp_json *j, uint32_t obj, const char *key, char *out, size_t cap){
    uint32_t node = lp_json_get(j, obj, key);
    if (node == LP_JSON_NONE) return;
    size_t len = 0;
    const char *s = lp_json_string(j, node, &len);
    if (s && out && cap) snprintf(out, cap, "%.*s", (int)len, s);
}

static int j_get_num(const lp_json *j, uint32_t obj, const char *key, double *out){
    uint32_t node = lp_json_get(j, obj, key);
    if (node == LP_JSON_NONE) return 0;
    return lp_json_number(j, node, out) ? 1 : 0;
}

static int j_get_bool(const lp_json *j, uint32_t obj, const char *key, int *out){
    uint32_t node = lp_json_get(j, obj, key);
    if (node == LP_JSON_NONE) return 0;
    bool b = false;
    if (!lp_json_bool(j, node, &b)) return 0;
    *out = b ? 1 : 0;
    return 1;
}

size_t lp_mold_schedule_add_plane(RecipeSchedule *rs, LpMoldPlaneKind kind, const char *subtype){
    char tag[96];
    const char *sub = (subtype && *subtype) ? subtype : "";
    if (kind == LP_MOLD_PLANE_TRAJECTORY) {
        if (*sub && strcmp(sub, "trajectory") != 0) snprintf(tag, sizeof tag, "trajectory:%s", sub);
        else snprintf(tag, sizeof tag, "trajectory");
    } else if (kind == LP_MOLD_PLANE_UNARY) snprintf(tag, sizeof tag, "unary");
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

static size_t parse_op_object(const lp_json *j, uint32_t obj, RecipeSchedule *rs, int is_lm_head){
    char op[64] = "", rtype[64] = "", metric[64] = "", scoring[32] = "";
    double max_out = 0.0;
    if (obj != LP_JSON_NONE && lp_json_kind(j, obj) == LP_JSON_OBJECT) {
        j_copy_str(j, obj, "op", op, sizeof op);
        j_copy_str(j, obj, "type", rtype, sizeof rtype);
        if (!*rtype) j_copy_str(j, obj, "relation", rtype, sizeof rtype);
        if (!*rtype) j_copy_str(j, obj, "predicate", rtype, sizeof rtype);
        j_copy_str(j, obj, "metric", metric, sizeof metric);
        j_copy_str(j, obj, "scoring", scoring, sizeof scoring);
        j_get_num(j, obj, "max_outside_probability", &max_out);
    }

    if (is_lm_head) {
        if (!strcmp(scoring, "set")) rs->lm_head_set_mode = 1;
        if (max_out > 0.0 && max_out < 1.0) rs->lm_head_max_outside_prob = max_out;
    }

    if (!strcmp(op, "relation") || !strcmp(op, "highway") || !strcmp(op, "couple")) {
        return lp_mold_schedule_add_plane(rs, LP_MOLD_PLANE_RELATION, *rtype ? rtype : "*");
    }
    if (!strcmp(op, "mask") || !strcmp(op, "syntax") || !strcmp(op, "deprel") || !strcmp(op, "upos") || !strcmp(op, "semantic")) {
        char msub[64];
        if (!strcmp(op, "semantic")) snprintf(msub, sizeof msub, "semantic");
        else if (!strcmp(op, "deprel") || !strcmp(op, "syntax")) snprintf(msub, sizeof msub, "mask:deprel");
        else if (!strcmp(op, "upos")) snprintf(msub, sizeof msub, "mask:upos");
        else snprintf(msub, sizeof msub, "mask:%s", *rtype ? rtype : "upos");
        return lp_mold_schedule_add_plane(rs, LP_MOLD_PLANE_RELATION, msub);
    }
    if (!strcmp(op, "metric") || !strcmp(op, "frechet") || !strcmp(op, "frechet_outliers") || !strcmp(op, "frechet_sub") ||
        !strcmp(op, "dtw") || !strcmp(op, "edr") || !strcmp(op, "angular") || !strcmp(op, "radial") || !strcmp(op, "hausdorff")) {
        const char *m = *metric ? metric : (!strcmp(op, "metric") ? "angular" : op);
        return lp_mold_schedule_add_plane(rs, LP_MOLD_PLANE_METRIC, m);
    }
    if (!strcmp(op, "unary") || !strcmp(op, "standing") || !strcmp(op, "consensus") || !strcmp(op, "ffn") || !strcmp(op, "swiglu")) {
        return lp_mold_schedule_add_plane(rs, LP_MOLD_PLANE_UNARY, "unary");
    }
    if (!strcmp(op, "follows") || !strcmp(op, "precedes") || !strcmp(op, "gapped")) {
        return lp_mold_schedule_add_plane(rs, LP_MOLD_PLANE_TRAJECTORY, op);
    }
    return lp_mold_schedule_add_plane(rs, LP_MOLD_PLANE_TRAJECTORY, *rtype ? rtype : "trajectory");
}

static int positive_integer(const lp_json *j,uint32_t obj,const char *key,uint32_t *dst){
    if (lp_json_get(j,obj,key)==LP_JSON_NONE) return 1;
    double value;
    if (!j_get_num(j,obj,key,&value) || !isfinite(value) || value < 1 ||
        value > UINT32_MAX || trunc(value)!=value) return 0;
    *dst=(uint32_t)value;
    return 1;
}

static int read_seeds(const lp_json *j, uint32_t voc, RecipeSchedule *rs){
    uint32_t seeds = lp_json_get(j, voc, "seeds");
    if (seeds == LP_JSON_NONE) return 1;
    if (lp_json_kind(j, seeds) != LP_JSON_ARRAY) return 0;
    uint32_t n = lp_json_count(j, seeds);
    if (n > MAX_MOLD_SEEDS) return 0;
    for (uint32_t i = 0; i < n; i++) {
        size_t len = 0;
        const char *s = lp_json_string(j, lp_json_item(j, seeds, i), &len);
        if (!s || !len || len >= sizeof rs->seeds[0] || memchr(s, 0, len)) return 0;
        memcpy(rs->seeds[rs->n_seeds++], s, len);
    }
    return 1;
}

static int default_seeds(RecipeSchedule *rs){
    static const unsigned char recipe[] = {
#include "mold_defaults.inc"
    };
    lp_json *j = lp_json_parse((const char *)recipe, sizeof(recipe) - 1);
    if (!j) return 0;
    uint32_t voc = lp_json_get(j, LP_JSON_ROOT, "vocab");
    int ok = voc != LP_JSON_NONE && lp_json_kind(j, voc) == LP_JSON_OBJECT &&
             read_seeds(j, voc, rs) && rs->n_seeds;
    lp_json_free(j);
    return ok;
}

int lp_mold_parse_recipe(const char *json, RecipeSchedule *rs){
    memset(rs, 0, sizeof *rs);
    rs->vocab_hops = MOLD_PROFILE_VOCAB_HOPS;
    rs->vocab_fanout = MOLD_PROFILE_VOCAB_FANOUT;
    rs->vocab_size = MOLD_PROFILE_VOCAB_SIZE;
    rs->rms_eps = MOLD_PROFILE_RMS_NORM_EPS;
    rs->rope_base = MOLD_PROFILE_ROPE_THETA;
    if (!json || !*json) return default_seeds(rs);
    lp_json *j = lp_json_parse(json, strlen(json));
    if (!j || lp_json_kind(j, LP_JSON_ROOT) != LP_JSON_OBJECT) {
        if (j) lp_json_free(j);
        return 0;
    }

    j_copy_str(j, LP_JSON_ROOT, "name", rs->name, sizeof rs->name);
    uint32_t profile = lp_json_get(j,LP_JSON_ROOT,"firmware");
    if (profile != LP_JSON_NONE) {
        size_t len = 0;
        const char *value = lp_json_string(j,profile,&len);
        if (!value || !len || len >= sizeof rs->firmware_path || memchr(value,0,len)) goto invalid;
        memcpy(rs->firmware_path,value,len);
        rs->firmware_path[len] = 0;
    }
    char mode_str[32] = "";
    j_copy_str(j, LP_JSON_ROOT, "mode", mode_str, sizeof mode_str);
    if (!strcasecmp(mode_str, "causal")) rs->mode = LP_MOLD_MODE_CAUSAL;
    else if (!strcasecmp(mode_str, "reranker") || !strcasecmp(mode_str, "embedding")) rs->mode = LP_MOLD_MODE_RERANKER;
    else if (!strcasecmp(mode_str, "handle") || !strcasecmp(mode_str, "handles") || !strcasecmp(mode_str, "blake3")) rs->mode = LP_MOLD_MODE_HANDLE;
    else if (!strcasecmp(mode_str, "qa")) rs->mode = LP_MOLD_MODE_QA;
    else if (!strcasecmp(mode_str, "qa-handle") || !strcasecmp(mode_str, "qa_handle")) rs->mode = LP_MOLD_MODE_QA_HANDLE;
    else rs->mode = LP_MOLD_MODE_AUTO;
    if (!positive_integer(j,LP_JSON_ROOT,"hidden_size",&rs->hidden_dim) ||
        !positive_integer(j,LP_JSON_ROOT,"num_layers",&rs->n_layers) ||
        !positive_integer(j,LP_JSON_ROOT,"num_attention_heads",&rs->n_heads) ||
        !positive_integer(j,LP_JSON_ROOT,"num_key_value_heads",&rs->n_kv_heads) ||
        !positive_integer(j,LP_JSON_ROOT,"intermediate_size",&rs->ffn_dim)) goto invalid;
    if (lp_json_get(j,LP_JSON_ROOT,"rms_norm_eps")!=LP_JSON_NONE &&
        (!j_get_num(j,LP_JSON_ROOT,"rms_norm_eps",&rs->rms_eps) ||
         !isfinite(rs->rms_eps) || rs->rms_eps<=0)) goto invalid;
    if (lp_json_get(j,LP_JSON_ROOT,"rope_theta")!=LP_JSON_NONE &&
        (!j_get_num(j,LP_JSON_ROOT,"rope_theta",&rs->rope_base) ||
         !isfinite(rs->rope_base) || rs->rope_base<=0)) goto invalid;
    int b = 0;
    if (j_get_bool(j, LP_JSON_ROOT, "tie_embeddings", &b)) rs->tied_embeddings = b;

    uint32_t lmh = lp_json_get(j, LP_JSON_ROOT, "lm_head");
    if (lmh != LP_JSON_NONE) rs->lm_head_plane = parse_op_object(j, lmh, rs, 1);

    uint32_t voc = lp_json_get(j, LP_JSON_ROOT, "vocab");
    if (voc != LP_JSON_NONE) {
        uint32_t hops=rs->vocab_hops, fanout=rs->vocab_fanout;
        if (lp_json_kind(j,voc)!=LP_JSON_OBJECT ||
            !positive_integer(j,voc,"size",&rs->vocab_size) ||
            !positive_integer(j,voc,"hops",&hops) || hops>INT_MAX ||
            !positive_integer(j,voc,"fanout",&fanout) || fanout>INT_MAX) goto invalid;
        rs->vocab_hops=(int)hops;
        rs->vocab_fanout=(int)fanout;
        if (!read_seeds(j, voc, rs)) goto invalid;
    }

    uint32_t layers = lp_json_get(j, LP_JSON_ROOT, "layers");
    if (layers != LP_JSON_NONE) {
        if (lp_json_kind(j,layers)!=LP_JSON_ARRAY) goto invalid;
        uint32_t nl = lp_json_count(j, layers);
        if (!nl || nl>MAX_MOLD_LAYERS || (rs->n_layers && rs->n_layers!=nl)) goto invalid;
        size_t li = 0;
        for (uint32_t i = 0; i < nl; i++) {
            uint32_t lo = lp_json_item(j, layers, i);
            if (lp_json_kind(j, lo) != LP_JSON_OBJECT) goto invalid;
            size_t nh = 0;
            uint32_t nkv=rs->n_kv_heads;
            if (!positive_integer(j,lo,"kv_heads",&nkv)) goto invalid;
            uint32_t ffn = lp_json_get(j, lo, "ffn");
            size_t ffn_p = (ffn != LP_JSON_NONE)
                ? parse_op_object(j, ffn, rs, 0)
                : lp_mold_schedule_add_plane(rs, LP_MOLD_PLANE_UNARY, "unary");
            uint32_t heads = lp_json_get(j, lo, "heads");
            if (heads != LP_JSON_NONE && lp_json_kind(j, heads) == LP_JSON_ARRAY) {
                uint32_t nheads = lp_json_count(j, heads);
                if (nheads>MAX_MOLD_HEADS) goto invalid;
                for (uint32_t h = 0; h < nheads; h++) {
                    rs->layer_heads[li][nh++] = parse_op_object(j, lp_json_item(j, heads, h), rs, 0);
                }
            }
            if (!nkv) nkv=(uint32_t)nh;
            if (!nh || (rs->n_heads && rs->n_heads!=nh) || (rs->n_kv_heads && rs->n_kv_heads!=nkv)) goto invalid;
            rs->layer_nheads[li] = nh;
            rs->layer_nkv[li] = nkv;
            rs->layer_ffn[li] = ffn_p;
            if (li == 0 && nh > 0) {
                rs->n_heads = (uint32_t)nh;
                rs->n_kv_heads = (uint32_t)nkv;
            }
            li++;
            rs->has_explicit_layers = 1;
        }
        if (li > 0) rs->n_layers = (uint32_t)li;
    }

    lp_json_free(j);
    return rs->n_seeds ? 1 : default_seeds(rs);
invalid:
    lp_json_free(j);
    return 0;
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
    if (!has_fw || !fw || !pred) return 0;
    for (int i = 0; i < fw->nrefuse_predicate; i++) {
        if (lp_id_eq(pred, &fw->id.refuse[i])) return 1;
    }
    return 0;
}

int lp_mold_predicate_allowed(const Firmware *fw, int has_fw, const lp_id *pred){
    if (!has_fw || !fw || !pred) return 1;
    if (lp_mold_is_refused_predicate(fw, has_fw, pred)) return 0;
    if (fw->nonly_predicate > 0) {
        for (int i = 0; i < fw->nonly_predicate; i++)
            if (lp_id_eq(pred, &fw->id.only[i])) return 1;
        return 0;
    }
    return 1;
}

int lp_mold_is_negate_relation(const Firmware *fw, int has_fw, const lp_id *pred){
    if (!has_fw || !fw || !pred) return 0;
    for (int i = 0; i < fw->nnegate_relation; i++) {
        if (lp_id_eq(pred, &fw->id.negate_relation[i])) return 1;
    }
    return 0;
}

double lp_mold_firmware_strand_weight(const Firmware *fw, int has_fw, const lp_id *tuple, size_t n){
    if (!has_fw || !fw || !tuple || n < 2) return 1.0;
    double w = strand_weight(fw, fw->id.weigh, tuple, (int)n);
    if (n >= 3) {
        for (int i = 0; i < fw->nlateral_relation; i++) {
            if (lp_id_eq(&tuple[1], &fw->id.lateral[i])) {
                w = lp_cond_series(w, fw->lambda);
                break;
            }
        }
    }
    return (isfinite(w) && w > 0.0) ? w : 1.0;
}

double lp_mold_firmware_plane_weight(const Firmware *fw, int has_fw, const PlaneDef *pd){
    if (!has_fw || !fw || !pd) return 1.0;
    int ekey = FW_E_HEADS;
    double plan_w = 1.0;
    if (pd->kind == LP_MOLD_PLANE_METRIC) {
        ekey = FW_E_SHAPE;
        plan_w = fw->planner_w_relax > 0.0 ? fw->planner_w_relax : 1.0;
    } else if (pd->kind == LP_MOLD_PLANE_UNARY) {
        ekey = FW_E_CONFIDENCE;
        plan_w = fw->planner_w_discriminate > 0.0 ? fw->planner_w_discriminate : 1.0;
    } else if (pd->kind == LP_MOLD_PLANE_TRAJECTORY) {
        ekey = !strcmp(pd->subtype, "gapped") ? FW_E_COOCCUR : FW_E_CONTINUITY;
        plan_w = fw->planner_w_extend > 0.0 ? fw->planner_w_extend : 1.0;
    } else if (pd->kind == LP_MOLD_PLANE_RELATION) {
        if (pd->is_inhibitory) {
            ekey = FW_E_AGREE;
            plan_w = fw->planner_w_discriminate > 0.0 ? fw->planner_w_discriminate : 1.0;
        } else if (!strncmp(pd->subtype, "mask:", 5)) {
            ekey = FW_E_SHARED;
            plan_w = fw->planner_w_discriminate > 0.0 ? fw->planner_w_discriminate : 1.0;
        } else if (!strcmp(pd->subtype, "IS_SYNONYM_OF") || !strcmp(pd->subtype, "IS_A") ||
                   !strcmp(pd->subtype, "HYPERNYM") || !strcmp(pd->subtype, "HAS_PART") ||
                   !strcmp(pd->subtype, "HAS_DEFINITION")) {
            ekey = FW_E_LEXICAL;
            plan_w = fw->planner_w_intersect > 0.0 ? fw->planner_w_intersect : 1.0;
        } else {
            ekey = FW_E_HEADS;
            plan_w = fw->planner_w_intersect > 0.0 ? fw->planner_w_intersect : 1.0;
        }
    }
    int rank = fw->nelect > 0 ? (fw->nelect + 1) : 6;
    for (int i = 0; i < fw->nelect; i++) {
        if (fw->elect[i] == ekey) { rank = i; break; }
    }
    double lam = (fw->lambda > 0.0 && fw->lambda < 0.9) ? fw->lambda : 0.05;
    double pw = pow(1.0 - lam, (double)rank) * plan_w;
    return (isfinite(pw) && pw > 0.05) ? pw : 0.05;
}

int lp_mold_is_refused_witness(const Firmware *fw, int has_fw, const lp_id *wit_id, const char *wit_name){
    if (!has_fw || !fw || fw->nrefuse_witness <= 0) return 0;
    for (int i = 0; i < fw->nrefuse_witness; i++) {
        if (wit_id && lp_id_eq(wit_id, &fw->id.refuse_witness[i])) return 1;
        if (wit_name && fw->refuse_witness[i][0] && !strcasecmp(wit_name, fw->refuse_witness[i])) return 1;
    }
    return 0;
}

/* Resolve bare names, directories and explicit files with the same loader
 * as a turn. A broken default must not silently disable firmware policy. */
int lp_mold_load_firmware(const RecipeSchedule *recipe, const char *override, Firmware *fw,
                          char *err, size_t cap){
    const char *requested = (override && *override) ? override : recipe->firmware_path;
    if (!fw) { snprintf(err,cap,"cannot allocate mold firmware"); return 1; }
    char details[512] = "";
    int rc = firmware_load_checked(requested,FW_PULL,fw,details,sizeof details);
    if (rc) snprintf(err,cap,"mold firmware '%s': %s",*requested ? requested : firmware_path(),details);
    return rc;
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

void lp_mold_free_curves(MoldCurves *cache,size_t nv){
    if (cache->points) for (size_t i = 0; i < nv; i++) free(cache->points[i]);
    free(cache->points);
    free(cache->lengths);
    *cache = (MoldCurves){0};
}

/* Every curve plane sees the same complete, ordered scalar occurrences.
 * Identity lookup is local to the ROM and never consumes display labels. */
bool lp_mold_project_curves(MoldCurves *cache,Reader *rd,const lp_id *ids,size_t nv){
    if (cache->points) return true;
    lp_handle_prefetch(rd,ids,nv);
    cache->points = calloc(nv,sizeof *cache->points);
    cache->lengths = calloc(nv,sizeof *cache->lengths);
    Ids path = {0};
    if (!cache->points || !cache->lengths) goto fail;
    for (size_t i = 0; i < nv; i++) {
        if (!lp_handle_scalars(rd,ids+i,SIZE_MAX/(4*sizeof(double)),&path)) goto fail;
        cache->lengths[i] = path.n;
        cache->points[i] = malloc(4*sizeof(double)*path.n);
        if (!cache->points[i]) goto fail;
        for (size_t j = 0; j < path.n; j++) {
            int32_t cp = lp_tier0_codepoint(T0,&path.v[j]);
            lp_ref atom = lp_ref_atom(T0,(uint32_t)cp);
            lp_coord_xyzm(&atom.c,cache->points[i]+4*j);
        }
    }
    lp_vec_free(&path);
    return true;
fail:
    lp_vec_free(&path);
    lp_mold_free_curves(cache,nv);
    return false;
}

bool lp_mold_build_metric_plane(EdgeBuf *eb, const char *subtype, Reader *rd,
                                const lp_id *ids, const double *coords4d,
                                size_t seeded_count, size_t nv, MoldCurves *cache){
    if (nv <= seeded_count + 1u) return true;
    size_t nc = nv - seeded_count;
    enum { M_ANGULAR, M_RADIAL, M_FRECHET, M_FRECHET_OUT, M_FRECHET_SUB, M_DTW, M_EDR, M_HAUSDORFF } mode = M_ANGULAR;
    if (subtype) {
        if (!strcmp(subtype, "radial")) mode = M_RADIAL;
        else if (!strcmp(subtype, "frechet")) mode = M_FRECHET;
        else if (!strcmp(subtype, "frechet_outliers")) mode = M_FRECHET_OUT;
        else if (!strcmp(subtype, "frechet_sub")) mode = M_FRECHET_SUB;
        else if (!strcmp(subtype, "dtw")) mode = M_DTW;
        else if (!strcmp(subtype, "edr")) mode = M_EDR;
        else if (!strcmp(subtype, "hausdorff")) mode = M_HAUSDORFF;
    }
    int need_curves = (mode >= M_FRECHET);
    if (need_curves && !lp_mold_project_curves(cache,rd,ids,nv)) return false;

    HilbSlot *order = malloc(sizeof(HilbSlot) * nc);
    double *radii = (mode == M_RADIAL) ? malloc(sizeof(double) * nv) : NULL;
    for (size_t i = 0; i < nc; i++) {
        size_t ti = seeded_count + i;
        lp_coord c;
        lp_coord_trunc(coords4d + ti * 4u, &c);
        order[i].idx = ti;
        order[i].hkey = lp_hilbert4(&c);
        if (radii) {
            const double *p = coords4d + ti * 4u;
            radii[ti] = sqrt(p[0]*p[0] + p[1]*p[1] + p[2]*p[2] + p[3]*p[3]);
        }
    }
    lp_sort(order, nc, sizeof(HilbSlot), cmp_hilb_slot);

    double **curves = cache->points;
    size_t *clens = cache->lengths;
    const size_t WIN = 24u, TOPK = 6u;
    for (size_t p = 0; p < nc; p++) {
        size_t i = order[p].idx;
        size_t lo = p > WIN ? p - WIN : 0;
        size_t hi = p + WIN + 1u < nc ? p + WIN + 1u : nc;
        int best_j[8]; double best_d[8]; size_t nb = 0;
        for (size_t q = lo; q < hi; q++) {
            if (q == p) continue;
            size_t j = order[q].idx;
            double d = INFINITY;
            if (mode == M_ANGULAR) {
                d = lp_angle4(coords4d + i * 4u, coords4d + j * 4u);
            } else if (mode == M_RADIAL && radii) {
                d = fabs(radii[i] - radii[j]) * 20.0;
            } else if (curves) {
                switch (mode) {
                case M_FRECHET:     d = lp_frechet4(curves[i], clens[i], curves[j], clens[j]); break;
                case M_FRECHET_OUT: d = lp_frechet4_outliers(curves[i], clens[i], curves[j], clens[j], 1u); break;
                case M_FRECHET_SUB: d = lp_frechet4_sub(curves[i], clens[i], curves[j], clens[j], NULL, NULL); break;
                case M_DTW: {
                    size_t stp = 0;
                    double raw = lp_dtw4(curves[i], clens[i], curves[j], clens[j], &stp);
                    d = stp ? raw / (double)stp : raw;
                    break;
                }
                case M_EDR:         d = (double)lp_edr4(curves[i], clens[i], curves[j], clens[j], 0.15); break;
                case M_HAUSDORFF:   d = lp_hausdorff4(curves[i], clens[i], curves[j], clens[j]); break;
                default:            d = lp_angle4(coords4d + i * 4u, coords4d + j * 4u); break;
                }
            }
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

    free(radii);
    free(order);
    return true;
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
    const char *out_path = NULL, *model_name = NULL, *recipe_arg = NULL, *fmt_str = NULL, *mode_str = NULL, *fw_arg = NULL;
    uint32_t max_vocab = 0, hidden_dim = 0, n_layers = 0, n_heads = 0, n_kv_heads = 0, ffn_dim = 0;
    int f16 = 0, tied = 0, mode = LP_MOLD_MODE_AUTO;
    const char *wit_args[64];
    size_t n_wit_args = 0;

    for (int a = 1; a < argc; a++) {
        if (!strcmp(argv[a], "-d") && a + 1 < argc) conninfo = argv[++a];
        else if (!strcmp(argv[a], "-o") && a + 1 < argc) out_path = argv[++a];
        else if (!strcmp(argv[a], "--format") && a + 1 < argc) fmt_str = argv[++a];
        else if (!strcmp(argv[a], "--mode") && a + 1 < argc) mode_str = argv[++a];
        else if (!strcmp(argv[a], "--name") && a + 1 < argc) model_name = argv[++a];
        else if (!strcmp(argv[a], "--recipe") && a + 1 < argc) recipe_arg = argv[++a];
        else if (!strcmp(argv[a], "--firmware") && a + 1 < argc) fw_arg = argv[++a];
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
        fprintf(stderr, "usage: laplace mold [-d conninfo] [-o out.gguf] [--format gguf|safetensors] [--mode auto|causal|reranker|handle|qa|qa-handle] [--firmware file_or_name] [--name model] [--recipe file_or_id] [--vocab N] [--dim D] [--layers L] [--heads H] [--kv-heads KV] [--ffn FF] [--f16] [--tie-embeddings] [--witness W ...] [out_path]\n");
        return 2;
    }

    if (mode_str) {
        if (!strcasecmp(mode_str, "auto")) mode = LP_MOLD_MODE_AUTO;
        else if (!strcasecmp(mode_str, "causal")) mode = LP_MOLD_MODE_CAUSAL;
        else if (!strcasecmp(mode_str, "reranker") || !strcasecmp(mode_str, "embedding")) mode = LP_MOLD_MODE_RERANKER;
        else if (!strcasecmp(mode_str, "handle") || !strcasecmp(mode_str, "handles") || !strcasecmp(mode_str, "blake3")) mode = LP_MOLD_MODE_HANDLE;
        else if (!strcasecmp(mode_str, "qa")) mode = LP_MOLD_MODE_QA;
        else if (!strcasecmp(mode_str, "qa-handle") || !strcasecmp(mode_str, "qa_handle")) mode = LP_MOLD_MODE_QA_HANDLE;
        else {
            fprintf(stderr, "laplace mold: unsupported --mode '%s' (expected auto, causal, reranker, handle, qa, or qa-handle)\n", mode_str);
            return 2;
        }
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
        .tied_embeddings = tied, .mode = mode, .recipe_json = recipe_json, .recipe_id_prefix = recipe_id_prefix
    };
    LpEngineMoldResponse resp;
    memset(&resp, 0, sizeof resp);
    int rc = lp_engine_mold_execute_fw(pg, &req, fw_arg, &resp);
    if (rc != 0 && resp.error[0]) fprintf(stderr, "laplace mold: %s\n", resp.error);

    PQfinish(pg);
    free(recipe_file_buf);
    return rc;
}
