/* Multi-Channel Substrate Extraction & Glicko-2 Fisher Attribution for Mold-a-Model (Sequence 25 / Export.md §25.2-25.7). */
#include "mold_internal.h"
#include "mold_profile.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>


void lp_mold_resolve_claim_attributions(PGconn *pg, const lp_idmap *touched_claims,
                                        const lp_id *wscope, int nwscope, int scoped,
                                        const Firmware *fw, int has_fw,
                                        EdgeBuf *ebufs, size_t n_planes,
                                        LpMoldFact *qa_facts, size_t *n_qa_facts);

static void causal_prefetch_tiers(PGconn *pg, lp_idmap *t1_cache, const lp_id *ids, size_t n){
    if (!pg || !t1_cache || !ids || !n) return;
    Ids miss = { 0 };
    for (size_t i = 0; i < n; i++) {
        if (lp_idmap_find(t1_cache, &ids[i]) < 0) lp_push(&miss, ids[i]);
    }
    if (!miss.n) { lp_vec_free(&miss); return; }
    int *tiers = malloc(sizeof(int) * miss.n);
    tiers_of(pg, miss.v, (int)miss.n, tiers);
    for (size_t i = 0; i < miss.n; i++) {
        size_t at = lp_idmap_put(t1_cache, &miss.v[i], NULL);
        *(uint8_t *)lp_idmap_at(t1_cache, at) = (tiers[i] >= 0 && tiers[i] <= 1) ? 1u : 0u;
    }
    free(tiers);
    lp_vec_free(&miss);
}

static int causal_is_surface(PGconn *pg, lp_idmap *t1_cache, const lp_id *id){
    if (!t1_cache) return 1;
    int64_t at = lp_idmap_find(t1_cache, id);
    if (at < 0) {
        causal_prefetch_tiers(pg, t1_cache, id, 1u);
        at = lp_idmap_find(t1_cache, id);
    }
    return at >= 0 && *(const uint8_t *)lp_idmap_at(t1_cache, (size_t)at) != 0u;
}

typedef struct {
    const lp_tier0_record *t0;
    const lp_highway      *hw;
    lp_idmap              *freq;
} QaWordFreqCtx;

static void qa_count_uax29_word(void *sink, size_t offset, size_t length, const lp_ref *value){
    (void)offset; (void)length;
    QaWordFreqCtx *c = (QaWordFreqCtx *)sink;
    if (!c || !value || value->tier > 1) return;
    /* Words come from realized human sentences — do NOT reject via lp_highway_contains,
     * which collides with ISO-639-3 3-letter codes ("the"=Tharu, "for"=Fore, "and"=Ansus,
     * "was"=Washo, "who"=...) and RDF shorthand "a"! Only require tier-0 letters/digits. */
    int64_t cp = lp_tier0_codepoint(c->t0, &value->id);
    if (cp >= 0 && !u_isalnum((UChar32)cp)) return;
    if (lp_mold_is_separator_entity(c->t0, &value->id)) return;
    bool fresh = false;
    size_t fi = lp_idmap_put(c->freq, &value->id, &fresh);
    uint32_t *cp_cnt = (uint32_t *)lp_idmap_at(c->freq, fi);
    *cp_cnt = fresh ? 1u : (*cp_cnt + 1u);
}

int lp_engine_mold_execute(PGconn *pg, const LpEngineMoldRequest *req, LpEngineMoldResponse *out){
    return lp_engine_mold_execute_fw(pg, req, NULL, out);
}

int lp_engine_mold_execute_fw(PGconn *pg, const LpEngineMoldRequest *req, const char *firmware_override, LpEngineMoldResponse *out){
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
    if (!lp_mold_parse_recipe(recipe_src, &rs)) {
        free(loaded_recipe); lp_text_free(tx);
        out->status_code = 2;
        snprintf(out->error, sizeof out->error, "invalid mold recipe, vocabulary, dimensions or layer schedule");
        return 2;
    }

    uint32_t max_vocab = req->max_vocab ? req->max_vocab : rs.vocab_size;
    uint32_t n_layers = req->n_layers ? req->n_layers : (rs.n_layers ? rs.n_layers : MOLD_PROFILE_NUM_LAYERS);
    uint32_t n_heads = req->n_heads ? req->n_heads : (rs.n_heads ? rs.n_heads : MOLD_PROFILE_NUM_ATTENTION_HEADS);
    uint32_t n_kv_heads = req->n_kv_heads ? req->n_kv_heads : (rs.n_kv_heads ? rs.n_kv_heads : n_heads);
    uint32_t hidden_dim = req->hidden_dim ? req->hidden_dim : rs.hidden_dim;
    int auto_hidden = (hidden_dim == 0u);
    uint32_t ffn_dim = req->ffn_dim ? req->ffn_dim : rs.ffn_dim;
    if (max_vocab<16 || (hidden_dim && hidden_dim<16) || n_layers>MAX_MOLD_LAYERS ||
        n_heads>MAX_MOLD_HEADS || (!ffn_dim && (auto_hidden ? max_vocab : hidden_dim)>UINT32_MAX/MOLD_PROFILE_FFN_MULTIPLIER) ||
        (rs.has_explicit_layers && (n_layers!=rs.n_layers || n_heads!=rs.n_heads || n_kv_heads!=rs.n_kv_heads))) {
        free(loaded_recipe); lp_text_free(tx);
        out->status_code = 2;
        snprintf(out->error,sizeof out->error,"mold dimensions violate the schedule or compiler bounds (vocab and explicit width >= 16, layers <= %d, heads <= %d)",MAX_MOLD_LAYERS,MAX_MOLD_HEADS);
        return 2;
    }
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
    int tied_emb = req->tied_embeddings ? 1 : rs.tied_embeddings;
    int mold_mode = req->mode ? req->mode : rs.mode;
    int is_qa_mode = (mold_mode == LP_MOLD_MODE_QA || mold_mode == LP_MOLD_MODE_QA_HANDLE);
    const char *mode_name = mold_mode == LP_MOLD_MODE_CAUSAL ? "causal"
                          : (mold_mode == LP_MOLD_MODE_RERANKER ? "reranker"
                          : (mold_mode == LP_MOLD_MODE_HANDLE ? "handle"
                          : (mold_mode == LP_MOLD_MODE_QA ? "qa"
                          : (mold_mode == LP_MOLD_MODE_QA_HANDLE ? "qa-handle" : "auto"))));

    if (!rs.has_explicit_layers) {
        size_t p_traj = lp_mold_schedule_add_plane(&rs, LP_MOLD_PLANE_TRAJECTORY, "trajectory");
        size_t p_prec = lp_mold_schedule_add_plane(&rs, LP_MOLD_PLANE_TRAJECTORY, "precedes");
        size_t p_gap  = lp_mold_schedule_add_plane(&rs, LP_MOLD_PLANE_TRAJECTORY, "gapped");
        size_t p_ang  = lp_mold_schedule_add_plane(&rs, LP_MOLD_PLANE_METRIC, "angular");
        size_t p_rad  = lp_mold_schedule_add_plane(&rs, LP_MOLD_PLANE_METRIC, "radial");
        size_t p_frec = lp_mold_schedule_add_plane(&rs, LP_MOLD_PLANE_METRIC, "frechet");
        size_t p_dtw  = lp_mold_schedule_add_plane(&rs, LP_MOLD_PLANE_METRIC, "dtw");
        size_t p_upos = lp_mold_schedule_add_plane(&rs, LP_MOLD_PLANE_RELATION, "mask:upos");
        size_t p_dep  = lp_mold_schedule_add_plane(&rs, LP_MOLD_PLANE_RELATION, "mask:deprel");
        size_t p_syn  = lp_mold_schedule_add_plane(&rs, LP_MOLD_PLANE_RELATION, "IS_SYNONYM_OF");
        size_t p_isa  = lp_mold_schedule_add_plane(&rs, LP_MOLD_PLANE_RELATION, "IS_A");
        size_t p_part = (mold_mode == LP_MOLD_MODE_CAUSAL) ? p_isa : lp_mold_schedule_add_plane(&rs, LP_MOLD_PLANE_RELATION, "HAS_PART");
        size_t p_def  = (mold_mode == LP_MOLD_MODE_CAUSAL) ? p_traj : lp_mold_schedule_add_plane(&rs, LP_MOLD_PLANE_RELATION, "HAS_DEFINITION");
        size_t p_sem  = lp_mold_schedule_add_plane(&rs, LP_MOLD_PLANE_RELATION, "semantic");
        size_t p_rel  = lp_mold_schedule_add_plane(&rs, LP_MOLD_PLANE_RELATION, "*");
        size_t p_uni  = lp_mold_schedule_add_plane(&rs, LP_MOLD_PLANE_UNARY, "unary");
        (void)p_prec; (void)p_gap; (void)p_rad; (void)p_dtw; (void)p_upos; (void)p_dep; (void)p_sem;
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
        if (mold_mode == LP_MOLD_MODE_RERANKER || mold_mode == LP_MOLD_MODE_HANDLE) {
            rs.lm_head_plane = p_sem;
            rs.lm_head_set_mode = 0;
        } else {
            rs.lm_head_plane = p_traj;
            if (mold_mode == LP_MOLD_MODE_CAUSAL) rs.lm_head_set_mode = 0;
        }
    }

    Firmware *mold_fw = calloc(1, sizeof *mold_fw);
    char fw_err[256] = "";
    const char *fw_req = (firmware_override && *firmware_override) ? firmware_override
                       : (rs.firmware_path[0] ? rs.firmware_path : NULL);
    char fw_resolved[512] = "";
    int has_fw = 0;
    if (fw_req) {
        if (!lp_mold_resolve_firmware_path(fw_req, fw_resolved, sizeof fw_resolved)) {
            free(loaded_recipe); free(mold_fw); lp_text_free(tx);
            out->status_code = 2;
            snprintf(out->error, sizeof out->error, "requested firmware '%s' not found", fw_req);
            return 2;
        }
        if (!mold_fw || firmware_load_checked(fw_resolved, FW_PULL, mold_fw, fw_err, sizeof fw_err) != 0) {
            free(loaded_recipe); free(mold_fw); lp_text_free(tx);
            out->status_code = 2;
            snprintf(out->error, sizeof out->error, "failed to load firmware '%s': %s", fw_resolved, fw_err);
            return 2;
        }
        has_fw = 1;
    } else {
        has_fw = (mold_fw && firmware_load_checked(NULL, FW_PULL, mold_fw, fw_err, sizeof fw_err) == 0);
    }
    if (has_fw) refuse_named(mold_fw);
    double fw_k = (has_fw && mold_fw->k > 0.0) ? mold_fw->k : 2.0;
    double fw_lambda = (has_fw && mold_fw->lambda > 0.0 && mold_fw->lambda < 1.0) ? mold_fw->lambda : 0.05;
    char fw_id_hex[33] = "";
    const char *fw_name_base = NULL;
    if (has_fw) {
        lp_id_hex(&mold_fw->id.image_id, fw_id_hex);
        const char *p = mold_fw->path;
        const char *sl = strrchr(p, '/'), *bs = strrchr(p, '\\');
        if (bs && (!sl || bs > sl)) sl = bs;
        fw_name_base = sl ? sl + 1 : p;
    }

    const lp_id *wscope = (req->authority && req->authority->scoped) ? req->authority->witnesses : NULL;
    int nwscope = (req->authority && req->authority->scoped) ? (int)req->authority->nwitnesses : 0;
    int scoped = (req->authority && req->authority->scoped) ? 1 : 0;

    lp_idmap *vmap = lp_idmap_new();
    size_t seeded_count = (mold_mode == LP_MOLD_MODE_HANDLE || mold_mode == LP_MOLD_MODE_QA_HANDLE)
        ? 3u : ((max_vocab >= 320u && !is_qa_mode) ? 259u : 3u);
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
        "book", "work", "life", "world", "system", "state", "force", "mind",
        "Hamlet", "gold", "Mars", "capital", "author", "symbol", "domesticated", "canine"
    };
    size_t n_seed_in = rs.n_seeds > 0 ? rs.n_seeds : (sizeof DEFAULT_SEEDS / sizeof DEFAULT_SEEDS[0]);
    for (size_t i = 0; i < n_seed_in && lp_idmap_count(vmap) < max_vocab; i++) {
        const char *sw = rs.n_seeds > 0 ? rs.seeds[i] : DEFAULT_SEEDS[i];
        lp_id sid;
        size_t slen = strlen(sw);
        if (slen == 37u && !strncmp(sw, "<lp:", 4) && sw[36] == '>' && lp_id_unhex(sw + 4, &sid)) {
            lp_idmap_put(vmap, &sid, NULL);
        } else if (slen == 32u && lp_id_unhex(sw, &sid)) {
            lp_idmap_put(vmap, &sid, NULL);
        } else {
            lp_ref r = lp_text_decompose(tx, (const uint8_t *)sw, slen, NULL, NULL);
            lp_idmap_put(vmap, &r.id, NULL);
        }
    }
    size_t n_seed_anchors = lp_idmap_count(vmap) > seeded_count ? (lp_idmap_count(vmap) - seeded_count) : 0u;

    EdgeBuf *ebufs = calloc(rs.n_planes + 2u, sizeof(EdgeBuf));
    lp_idmap *unary_feats = lp_idmap_new();
    lp_idmap *touched_claims = lp_idmap_new();
    lp_idmap *seed_langs = lp_idmap_new();
    lp_idmap *qa_traj_freq = is_qa_mode ? lp_idmap_sized(sizeof(uint32_t)) : NULL;
    lp_idmap *t1_cache = (mold_mode == LP_MOLD_MODE_CAUSAL) ? lp_idmap_sized(sizeof(uint8_t)) : NULL;

    int need_traj = 0, need_unary = 0;
    size_t traj_plane_idx = 0, unary_plane_idx = 0;
    int traj_precedes_idx = -1, traj_gapped_idx = -1;
    int mask_upos_idx = -1, mask_deprel_idx = -1, sem_claim_idx = -1, def_plane_idx = -1;
    for (size_t p = 0; p < rs.n_planes; p++) {
        if (rs.planes[p].kind == LP_MOLD_PLANE_TRAJECTORY) {
            if (!strcmp(rs.planes[p].subtype, "precedes")) traj_precedes_idx = (int)p;
            else if (!strcmp(rs.planes[p].subtype, "gapped")) traj_gapped_idx = (int)p;
            else { need_traj = 1; traj_plane_idx = p; }
        }
        if (rs.planes[p].kind == LP_MOLD_PLANE_UNARY) { need_unary = 1; unary_plane_idx = p; }
        if (rs.planes[p].kind == LP_MOLD_PLANE_RELATION) {
            if (!strcmp(rs.planes[p].subtype, "mask:upos")) mask_upos_idx = (int)p;
            else if (!strcmp(rs.planes[p].subtype, "mask:deprel")) mask_deprel_idx = (int)p;
            else if (!strcmp(rs.planes[p].subtype, "semantic")) sem_claim_idx = (int)p;
            else if (!strcmp(rs.planes[p].subtype, "HAS_DEFINITION")) def_plane_idx = (int)p;
        }
    }
    if (traj_precedes_idx >= 0 || traj_gapped_idx >= 0) need_traj = 1;
    if (is_qa_mode) {
        if (!need_traj) {
            traj_plane_idx = lp_mold_schedule_add_plane(&rs, LP_MOLD_PLANE_TRAJECTORY, "trajectory");
            need_traj = 1;
        }
        if (def_plane_idx < 0) {
            def_plane_idx = (int)lp_mold_schedule_add_plane(&rs, LP_MOLD_PLANE_RELATION, "HAS_DEFINITION");
        }
    }

    int hops = is_qa_mode ? 1 : (rs.vocab_hops > 0 ? rs.vocab_hops : 2);
    int fan = rs.vocab_fanout > 0 ? rs.vocab_fanout : 64;
    size_t expanded_upto = seeded_count;

    Lexicalization mold_lx;
    memset(&mold_lx, 0, sizeof mold_lx);
    int has_lx = has_fw && mold_fw->lexical[0][0] && lexicalization_of(tx, mold_fw, &mold_lx);
    lp_id synset_rel_id = (has_fw && mold_fw->nsense_predicate > 0) ? mold_fw->id.sense_rel[0] : lp_text_decompose(tx, (const uint8_t *)"reference", 9, NULL, NULL).id;
    lp_id synset_rel_id2 = lp_text_decompose(tx, (const uint8_t *)"synset", 6, NULL, NULL).id;
    lp_id sense_rel_id = has_lx ? mold_lx.sense : ((has_fw && mold_fw->nup > 0) ? mold_fw->id.up[0] : lp_text_decompose(tx, (const uint8_t *)"lexical sense", 13, NULL, NULL).id);
    lp_id def_rel_id = (has_fw && mold_fw->ngloss_predicate > 1) ? mold_fw->id.gloss_rel[1] : lp_text_decompose(tx, (const uint8_t *)"definition", 10, NULL, NULL).id;

    for (int hop = 0; hop < hops; hop++) {
        double hop_decay = (hop > 0) ? pow(lp_clamp01(1.0 - fw_lambda), (double)hop) : 1.0;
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

                if (hop == 0 && nps0 > 0) {
                    lp_idmap *lang_cnt = lp_idmap_sized(sizeof(uint32_t));
                    lp_idmap *sv_lang_seen = lp_idmap_new();
                    for (int r = 0; r < nps0; r++) {
                        int su = sp0[r].src;
                        if (su < 0 || (size_t)su >= n_uniq_senses) continue;
                        path_into(&pts_s, lp_path_of(sp0[r].path, (size_t)sp0[r].path_len));
                        if (pts_s.n < 3) continue;
                        if (hw && !lp_highway_contains(hw, &pts_s.v[1])) continue;
                        for (size_t sr = 0; sr < n_sref; sr++) {
                            if (sref_u[sr] != (size_t)su) continue;
                            lp_id pair_k;
                            lp_id pair_in[2] = { all_keys[sref_vidx[sr]], pts_s.v[1] };
                            lp_id_compose(pair_in, 2, &pair_k);
                            if (lp_idmap_find(sv_lang_seen, &pair_k) >= 0) continue;
                            lp_idmap_put(sv_lang_seen, &pair_k, NULL);
                            bool is_new = false;
                            size_t li = lp_idmap_put(lang_cnt, &pts_s.v[1], &is_new);
                            uint32_t *cp = (uint32_t *)lp_idmap_at(lang_cnt, li);
                            *cp = is_new ? 1u : (*cp + 1u);
                        }
                    }
                    uint32_t max_lc = 0;
                    size_t nlc = lp_idmap_count(lang_cnt);
                    const lp_id *lkeys = lp_idmap_keys(lang_cnt);
                    for (size_t li = 0; li < nlc; li++) {
                        uint32_t c = *(const uint32_t *)lp_idmap_at(lang_cnt, li);
                        if (c > max_lc) max_lc = c;
                    }
                    for (size_t li = 0; li < nlc; li++) {
                        uint32_t c = *(const uint32_t *)lp_idmap_at(lang_cnt, li);
                        if (max_lc > 0 && (is_qa_mode ? (c == max_lc) : (c * 2u >= max_lc)))
                            lp_idmap_put(seed_langs, &lkeys[li], NULL);
                    }
                    lp_idmap_free(sv_lang_seen);
                    lp_idmap_free(lang_cnt);
                }

                for (int r = 0; r < nps0; r++) {
                    int su = sp0[r].src;
                    if (su < 0 || (size_t)su >= n_uniq_senses) continue;
                    path_into(&pts_s, lp_path_of(sp0[r].path, (size_t)sp0[r].path_len));
                    if (pts_s.n < 3) continue;
                    if (lp_idmap_count(seed_langs) > 0 && lp_idmap_find(seed_langs, &pts_s.v[1]) < 0)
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

                size_t n_uniq_syn = lp_idmap_count(uniq_syn_map);
                if (n_uniq_syn > 0) {
                    const lp_id *uniq_syn_ids = lp_idmap_keys(uniq_syn_map);
                    double *uniq_boost = malloc(sizeof(double) * n_uniq_syn);
                    for (size_t u = 0; u < n_uniq_syn; u++) uniq_boost[u] = 1.0;
                    int nsdf = 0;
                    LpSalienceRow *sdf = salience_df_of(pg, uniq_syn_ids, (int)n_uniq_syn, &nsdf);
                    for (int r = 0; r < nsdf; r++) {
                        int64_t ui = lp_idmap_find(uniq_syn_map, &sdf[r].id);
                        if (ui >= 0 && sdf[r].df > 0) uniq_boost[ui] = 1.0 + log1p((double)sdf[r].df);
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

        if (need_traj) {
            if (mold_mode != LP_MOLD_MODE_CAUSAL && hop == 0 && n_uniq_syn > 0) {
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
                        lp_id lang_rel = (has_fw && mold_fw->language[0][0]) ? mold_fw->id.language[0] : lp_text_decompose(tx, (const uint8_t *)"language", 8, NULL, NULL).id;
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

                    lp_sort(cands, n_dobj, sizeof(DefCand), lp_mold_cmp_def_cand);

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
                            lp_mold_eb_push(&ebufs[traj_plane_idx], dc->src_vidx, (int)di, dw, &dc->claim_id, NULL);
                            lp_mold_eb_push(&ebufs[traj_plane_idx], (int)di, 2, dw, &dc->claim_id, NULL);
                            if (def_plane_idx >= 0) {
                                lp_mold_eb_push(&ebufs[def_plane_idx], dc->src_vidx, (int)di, dw, &dc->claim_id, NULL);
                                lp_mold_eb_push(&ebufs[def_plane_idx], (int)di, 2, dw, &dc->claim_id, NULL);
                            }
                            if (sem_claim_idx >= 0) {
                                lp_mold_eb_push(&ebufs[sem_claim_idx], dc->src_vidx, (int)di, dw, &dc->claim_id, NULL);
                                lp_mold_eb_push(&ebufs[sem_claim_idx], (int)di, 2, dw, &dc->claim_id, NULL);
                            }
                            lp_idmap_put(touched_claims, &dc->claim_id, NULL);
                        }
                    }
                    free(cands); free(src_defs_added); free(def_inlang);
                }
                lp_vec_free(&dpts);
                free(def_objs); free(def_src); free(def_want_lang); free(def_w); free(def_cl);
            }

            int traj_fan = fan < 2048 ? 2048 : fan;
            int *hub = calloc(batch_n * 2u, sizeof(int));
            int nh = 0;
            Hold *h = holds_capped_scoped(pg, bkeys, (int)batch_n, traj_fan, 0, 2, wscope, nwscope, scoped, hub, &nh);
            Ids pts = { 0 }, words = { 0 };
            if (t1_cache) {
                Ids cand_t1 = { 0 };
                for (int r = 0; r < nh; r++) {
                    if (h[r].claim || h[r].tier <= 2) continue;
                    size_t nv_p = lp_path_ids(h[r].path, (size_t)h[r].path_len, NULL, 0);
                    if (nv_p < 2u) continue;
                    lp_vec_reserve(&pts, nv_p);
                    nv_p = lp_path_ids(h[r].path, (size_t)h[r].path_len, pts.v, nv_p);
                    for (size_t k = 0; k < nv_p; k++) {
                        if (lp_mold_is_valid_vocab_entity(t0, hw, &pts.v[k])) lp_push(&cand_t1, pts.v[k]);
                    }
                }
                causal_prefetch_tiers(pg, t1_cache, cand_t1.v, cand_t1.n);
                lp_vec_free(&cand_t1);
            }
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
                    if (lp_mold_is_refused_predicate(mold_fw, has_fw, &vid)) has_schema = 1;
                    if (hw && lp_highway_contains(hw, &vid)) has_schema = 1;
                }
                if (has_schema) continue;

                size_t nv_p = lp_path_ids(h[r].path, (size_t)h[r].path_len, NULL, 0);
                if (nv_p < 2u) continue;
                lp_vec_reserve(&pts, nv_p);
                nv_p = lp_path_ids(h[r].path, (size_t)h[r].path_len, pts.v, nv_p);
                words.n = 0;
                for (size_t k = 0; k < nv_p; k++) {
                    if (!lp_mold_is_valid_vocab_entity(t0, hw, &pts.v[k])) continue;
                    if (t1_cache && h[r].tier > 2 && !causal_is_surface(pg, t1_cache, &pts.v[k])) continue;
                    lp_push(&words, pts.v[k]);
                }
                for (size_t k = 0; k < words.n; k++) {
                    if (qa_traj_freq) {
                        bool fresh = false;
                        size_t fi = lp_idmap_put(qa_traj_freq, &words.v[k], &fresh);
                        uint32_t *cp = (uint32_t *)lp_idmap_at(qa_traj_freq, fi);
                        *cp = fresh ? 1u : (*cp + 1u);
                    }
                }
                if (!is_qa_mode) for (size_t k = 0; k + 1u < words.n; k++) {
                    if (lp_id_eq(&words.v[k], &words.v[k + 1u])) continue;
                    int64_t i0 = lp_idmap_find(vmap, &words.v[k]);
                    if (i0 < 0 && lp_idmap_count(vmap) < max_vocab) i0 = (int64_t)lp_idmap_put(vmap, &words.v[k], NULL);
                    int64_t i1 = lp_idmap_find(vmap, &words.v[k + 1u]);
                    if (i1 < 0 && lp_idmap_count(vmap) < max_vocab) i1 = (int64_t)lp_idmap_put(vmap, &words.v[k + 1u], NULL);
                    if (i0 >= 0 && i1 >= 0) {
                        lp_mold_eb_push(&ebufs[traj_plane_idx], (int)i0, (int)i1, 1.0, &h[r].entity, NULL);
                        if (traj_precedes_idx >= 0)
                            lp_mold_eb_push(&ebufs[traj_precedes_idx], (int)i1, (int)i0, 1.0, &h[r].entity, NULL);
                        if (k + 2u < words.n && !lp_id_eq(&words.v[k], &words.v[k + 2u])) {
                            int64_t i2 = lp_idmap_find(vmap, &words.v[k + 2u]);
                            if (i2 >= 0) {
                                lp_mold_eb_push(&ebufs[traj_plane_idx], (int)i0, (int)i2, 0.5, &h[r].entity, NULL);
                                if (traj_gapped_idx >= 0) {
                                    lp_mold_eb_push(&ebufs[traj_gapped_idx], (int)i0, (int)i2, 1.0, &h[r].entity, NULL);
                                    lp_mold_eb_push(&ebufs[traj_gapped_idx], (int)i2, (int)i0, 1.0, &h[r].entity, NULL);
                                }
                            }
                        }
                        if (traj_gapped_idx >= 0 && k + 3u < words.n && !lp_id_eq(&words.v[k], &words.v[k + 3u])) {
                            int64_t i3 = lp_idmap_find(vmap, &words.v[k + 3u]);
                            if (i3 >= 0) {
                                lp_mold_eb_push(&ebufs[traj_gapped_idx], (int)i0, (int)i3, 0.5, &h[r].entity, NULL);
                                lp_mold_eb_push(&ebufs[traj_gapped_idx], (int)i3, (int)i0, 0.5, &h[r].entity, NULL);
                            }
                        }
                    }
                }
            }
            lp_vec_free(&words); lp_vec_free(&pts);
            holds_free(h, nh); free(hub);

            /* In QA mode, common seeds (France/dog/water/gold) exceed holds_capped_scoped's hub cap,
             * so sample up to 48 real observations per seed via LP_SQL_FORWARD_HOLDERS (never aborts
             * on hubs!), realize their text in one batch, and split via ICU UAX #29 into surface words
             * (including single-letter alphabetic words like "a"/"I" and capitalized "What"/"Who") so
             * framing words in ANY seed language enter qa_traj_freq cleanly with zero hardcoded lists! */
            if (is_qa_mode && qa_traj_freq) {
                Args fha = { 0 };
                arg_ids(&fha, bkeys, batch_n);
                arg_i64(&fha, 96);
                if (scoped) arg_ids(&fha, wscope, (size_t)nwscope); else arg_null(&fha);
                arg_form_bounds(&fha,(LpFormFilter){0},true);
                arg_i16(&fha,2); /* observation trajectories */
                PGresult *fhq = db_call_try(pg, LP_SQL_FORWARD_HOLDERS, &fha, NULL, 0);
                args_free(&fha);
                if (fhq) {
                    int fnr = PQntuples(fhq);
                    Ids obs_ids = { 0 };
                    for (int r = 0; r < fnr && obs_ids.n < 640u; r++) {
                        if (col_i32(fhq, r, 5) == 1) continue; /* skip claim rows */
                        if (PQgetisnull(fhq, r, 2)) continue;
                        const uint8_t *pb = (const uint8_t *)PQgetvalue(fhq, r, 2);
                        size_t pl = (size_t)PQgetlength(fhq, r, 2);
                        if (lp_is_internal_metadata_path(tx, pb, pl)) continue;
                        lp_push(&obs_ids, *col_id(fhq, r, 1));
                    }
                    PQclear(fhq);
                    /* Also include the seed-language WordNet definitions we already collected! */
                    if (def_plane_idx >= 0) {
                        const lp_id *vk = lp_idmap_keys(vmap);
                        size_t vcnt = lp_idmap_count(vmap);
                        for (size_t e = 0; e < ebufs[def_plane_idx].n && obs_ids.n < 704u; e++) {
                            int col = ebufs[def_plane_idx].cols[e];
                            if (col >= (int)seeded_count && (size_t)col < vcnt) lp_push(&obs_ids, vk[col]);
                        }
                    }
                    if (obs_ids.n > 0) {
                        Reader *frd = reader_new(pg);
                        if (frd) {
                            reader_prefetch(frd, obs_ids.v, obs_ids.n, 256);
                            QaWordFreqCtx wfc = { .t0 = t0, .hw = hw, .freq = qa_traj_freq };
                            for (size_t oi = 0; oi < obs_ids.n; oi++) {
                                char *otxt = reader_text(frd, &obs_ids.v[oi], 256);
                                if (!otxt || !*otxt) { free(otxt); continue; }
                                lp_text_decompose_segments(tx, (const uint8_t *)otxt, strlen(otxt),
                                                           NULL, NULL, qa_count_uax29_word, &wfc);
                                free(otxt);
                            }
                            reader_free(frd);
                        }
                    }
                    lp_vec_free(&obs_ids);
                }
            }

            if (!is_qa_mode) for (size_t sk = 0; sk < batch_n; sk++) {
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
                if (t1_cache && fnr > 0) {
                    Ids fc = { 0 };
                    for (int r = 0; r < fnr; r++) {
                        if (!PQgetisnull(fq, r, 2)) lp_push(&fc, *col_id(fq, r, 2));
                    }
                    causal_prefetch_tiers(pg, t1_cache, fc.v, fc.n);
                    lp_vec_free(&fc);
                }
                for (int r = 0; r < fnr; r++) {
                    if (PQgetisnull(fq, r, 2)) continue;
                    const lp_id *nxt = col_id(fq, r, 2);
                    int64_t times = col_i64(fq, r, 3);
                    if (times <= 0 || !nxt) continue;
                    if (lp_mold_is_valid_vocab_entity(t0, hw, nxt)) {
                        if (t1_cache && !causal_is_surface(pg, t1_cache, nxt)) continue;
                        int64_t i1 = lp_idmap_find(vmap, nxt);
                        if (i1 < 0 && lp_idmap_count(vmap) < max_vocab) i1 = (int64_t)lp_idmap_put(vmap, nxt, NULL);
                        if (i1 >= 0 && i0 != i1) {
                            lp_mold_eb_push_full(&ebufs[traj_plane_idx], (int)i0, (int)i1, log1p((double)times), NULL, "trajectory", "trajectory");
                            if (traj_precedes_idx >= 0)
                                lp_mold_eb_push_full(&ebufs[traj_precedes_idx], (int)i1, (int)i0, log1p((double)times), NULL, "trajectory", "trajectory");
                        }
                    } else if (lp_mold_is_separator_entity(t0, nxt)) {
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
                    if (t1_cache && snr > 0) {
                        Ids sc = { 0 };
                        for (int r = 0; r < snr; r++) {
                            if (col_i32(sq, r, 0) == 1 && !PQgetisnull(sq, r, 2)) lp_push(&sc, *col_id(sq, r, 2));
                        }
                        causal_prefetch_tiers(pg, t1_cache, sc.v, sc.n);
                        lp_vec_free(&sc);
                    }
                    for (int r = 0; r < snr; r++) {
                        int32_t si_col = col_i32(sq, r, 0);
                        if (si_col != 1 || PQgetisnull(sq, r, 2)) continue;
                        const lp_id *nxt = col_id(sq, r, 2);
                        int64_t times = col_i64(sq, r, 3);
                        if (times <= 0 || !nxt || !lp_mold_is_valid_vocab_entity(t0, hw, nxt)) continue;
                        if (t1_cache && !causal_is_surface(pg, t1_cache, nxt)) continue;
                        int64_t i1 = lp_idmap_find(vmap, nxt);
                        if (i1 < 0 && lp_idmap_count(vmap) < max_vocab) i1 = (int64_t)lp_idmap_put(vmap, nxt, NULL);
                        if (i1 >= 0 && i0 != i1) {
                            lp_mold_eb_push_full(&ebufs[traj_plane_idx], (int)i0, (int)i1, log1p((double)times), NULL, "trajectory", "trajectory");
                            if (traj_precedes_idx >= 0)
                                lp_mold_eb_push_full(&ebufs[traj_precedes_idx], (int)i1, (int)i0, log1p((double)times), NULL, "trajectory", "trajectory");
                        }
                    }
                    PQclear(sq);
                }
                lp_vec_free(&seps);
            }
        }

        if (!is_qa_mode) for (size_t p = 0; p < rs.n_planes; p++) {
            if (rs.planes[p].kind != LP_MOLD_PLANE_RELATION) continue;
            if (!strcmp(rs.planes[p].subtype, "mask:upos") ||
                !strcmp(rs.planes[p].subtype, "mask:deprel") ||
                !strcmp(rs.planes[p].subtype, "semantic"))
                continue;
            /* Seed-language-filtered, language-unwrapped definitions are already
             * populated cleanly into HAS_DEFINITION and semantic above; skip the
             * raw multilingual synset-definition expansion that leaks foreign glosses. */
            if (!strcmp(rs.planes[p].subtype, "HAS_DEFINITION") && need_traj && mold_mode != LP_MOLD_MODE_CAUSAL)
                continue;
            lp_id preds[8];
            size_t npreds = lp_mold_resolve_relation_predicates(tx, rs.planes[p].subtype, preds);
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
                        if (!lp_mold_predicate_allowed(mold_fw, has_fw, &pts.v[1])) continue;
                        int other = lp_tuple_other(pts.v, pts.n, &bkeys[s]);
                        if (other < 0 || lp_id_eq(&pts.v[other], &bkeys[s])) continue;
                        if (!lp_mold_is_valid_vocab_entity(t0, hw, &pts.v[other])) continue;

                        int inhib = rs.planes[p].is_inhibitory || lp_mold_is_negate_relation(mold_fw, has_fw, &pts.v[1]);
                        double sw = lp_mold_firmware_strand_weight(mold_fw, has_fw, pts.v, pts.n);
                        double w = lp_mold_signed_claim_conductance(&h[r].r, fw_k, inhib) * sw * hop_decay;
                        int64_t i0 = (int64_t)(base_vidx + (size_t)s);
                        int64_t i1 = lp_idmap_find(vmap, &pts.v[other]);
                        if (i1 < 0 && lp_idmap_count(vmap) < max_vocab && causal_is_surface(pg, t1_cache, &pts.v[other]))
                            i1 = (int64_t)lp_idmap_put(vmap, &pts.v[other], NULL);
                        if (i1 >= 0 && i0 != i1) {
                            lp_mold_eb_push(&ebufs[p], (int)i0, (int)i1, w, &h[r].entity, NULL);
                            if (sem_claim_idx >= 0 && !rs.planes[p].is_inhibitory && w > 0.0)
                                lp_mold_eb_push(&ebufs[sem_claim_idx], (int)i0, (int)i1, w, &h[r].entity, NULL);
                            lp_idmap_put(touched_claims, &h[r].entity, NULL);
                        }
                    }
                    holds_free(h, nh);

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
                            if (pts.n < 3 || !lp_id_eq(&pts.v[0], &uniq_syn_ids[us])) continue;
                            if (!lp_mold_predicate_allowed(mold_fw, has_fw, &pts.v[1])) continue;
                            const lp_id *tgt = &pts.v[pts.n - 1];
                            if (lp_id_eq(tgt, &uniq_syn_ids[us])) continue;
                            int inhib = rs.planes[p].is_inhibitory || lp_mold_is_negate_relation(mold_fw, has_fw, &pts.v[1]);
                            double sw = lp_mold_firmware_strand_weight(mold_fw, has_fw, pts.v, pts.n);
                            double w = lp_mold_signed_claim_conductance(&sh[r].r, fw_k, inhib) * sw * hop_decay;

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
                            } else if (lp_mold_is_valid_vocab_entity(t0, hw, tgt)) {
                                int64_t i1 = lp_idmap_find(vmap, tgt);
                                if (i1 < 0 && lp_idmap_count(vmap) < max_vocab) i1 = (int64_t)lp_idmap_put(vmap, tgt, NULL);
                                if (i1 >= 0) {
                                    for (size_t k = 0; k < n_syn; k++) {
                                        if (syn_to_uniq[k] != (size_t)us) continue;
                                        int i0 = syn_src_vidx[k];
                                        if (i0 != (int)i1) {
                                            lp_mold_eb_push(&ebufs[p], i0, (int)i1, w, &sh[r].entity, NULL);
                                            if (sem_claim_idx >= 0 && !rs.planes[p].is_inhibitory && w > 0.0)
                                                lp_mold_eb_push(&ebufs[sem_claim_idx], i0, (int)i1, w, &sh[r].entity, NULL);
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
                                if (!lp_mold_is_valid_vocab_entity(t0, hw, lemma)) continue;
                                int64_t i1 = lp_idmap_find(vmap, lemma);
                                if (i1 < 0 && lp_idmap_count(vmap) < max_vocab) i1 = (int64_t)lp_idmap_put(vmap, lemma, NULL);
                                if (i1 < 0) continue;
                                for (size_t ts = 0; ts < n_tsyn; ts++) {
                                    if (tgt_u[ts] != (size_t)uts) continue;
                                    int i0 = tgt_src[ts];
                                    if (i0 != (int)i1) {
                                        lp_mold_eb_push(&ebufs[p], i0, (int)i1, tgt_w[ts], &tgt_cl[ts], NULL);
                                        if (sem_claim_idx >= 0 && !rs.planes[p].is_inhibitory && tgt_w[ts] > 0.0)
                                            lp_mold_eb_push(&ebufs[sem_claim_idx], i0, (int)i1, tgt_w[ts], &tgt_cl[ts], NULL);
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
                                    if (!lp_mold_is_valid_vocab_entity(t0, hw, lemma)) continue;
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
                                                lp_mold_eb_push(&ebufs[p], i0, (int)i1, tgt_w[ts], &tgt_cl[ts], NULL);
                                                if (sem_claim_idx >= 0 && !rs.planes[p].is_inhibitory && tgt_w[ts] > 0.0)
                                                    lp_mold_eb_push(&ebufs[sem_claim_idx], i0, (int)i1, tgt_w[ts], &tgt_cl[ts], NULL);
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
                    if (pts.n >= 3 && !lp_mold_predicate_allowed(mold_fw, has_fw, &pts.v[1])) continue;
                    int other = lp_tuple_other(pts.v, pts.n, &bkeys[s]);
                    if (other < 0 || lp_id_eq(&pts.v[other], &bkeys[s])) continue;

                    int inhib = (pts.n >= 3) && lp_mold_is_negate_relation(mold_fw, has_fw, &pts.v[1]);
                    double sw = lp_mold_firmware_strand_weight(mold_fw, has_fw, pts.v, pts.n);
                    double w = lp_mold_signed_claim_conductance(&h[r].r, fw_k, inhib) * sw * hop_decay;
                    int64_t i0 = (int64_t)(base_vidx + (size_t)s);
                    if (pts.n == 2 || (hw && lp_highway_bank_of(hw, &pts.v[other], NULL))) {
                        if (need_unary) {
                            size_t fidx = lp_idmap_put(unary_feats, &pts.v[other], NULL);
                            lp_mold_eb_push(&ebufs[unary_plane_idx], (int)i0, (int)fidx, w, &h[r].entity, NULL);
                            lp_idmap_put(touched_claims, &h[r].entity, NULL);
                        }
                        continue;
                    }
                    if (!lp_mold_is_valid_vocab_entity(t0, hw, &pts.v[other])) continue;
                    int64_t i1 = lp_idmap_find(vmap, &pts.v[other]);
                    if (i1 < 0 && lp_idmap_count(vmap) < max_vocab && causal_is_surface(pg, t1_cache, &pts.v[other]))
                        i1 = (int64_t)lp_idmap_put(vmap, &pts.v[other], NULL);
                    if (i1 >= 0 && i0 != i1) {
                        lp_mold_eb_push(&ebufs[p], (int)i0, (int)i1, w, &h[r].entity, NULL);
                        const lp_bank *dep_bk = hw ? lp_highway_bank(hw, "deprel") : NULL;
                        int is_dep = (dep_bk && pts.n >= 3 && lp_highway_slot(hw, dep_bk->list, &pts.v[1]) >= 0);
                        if (is_dep && mask_deprel_idx >= 0)
                            lp_mold_eb_push(&ebufs[mask_deprel_idx], (int)i0, (int)i1, w, &h[r].entity, NULL);
                        if (!is_dep && sem_claim_idx >= 0)
                            lp_mold_eb_push(&ebufs[sem_claim_idx], (int)i0, (int)i1, w, &h[r].entity, NULL);
                        lp_idmap_put(touched_claims, &h[r].entity, NULL);
                    }
                }
                holds_free(h, nh);
                free(hub);
            }
            lp_vec_free(&pts);
        }

        if (!is_qa_mode && need_unary && ebufs[unary_plane_idx].n == 0) {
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
                double w = lp_mold_signed_claim_conductance(&h[r].r, fw_k, 0);
                size_t fidx = lp_idmap_put(unary_feats, &pts.v[other], NULL);
                lp_mold_eb_push(&ebufs[unary_plane_idx], (int)(base_vidx + (size_t)s), (int)fidx, w, &h[r].entity, NULL);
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

    LpMoldFact *qa_facts = NULL;
    size_t n_qa_facts = 0;
    if (is_qa_mode) {
        const EdgeBuf *def_src = (def_plane_idx >= 0) ? &ebufs[def_plane_idx] : NULL;
        EdgeBuf *attr_dst = (sem_claim_idx >= 0) ? &ebufs[sem_claim_idx] : &ebufs[traj_plane_idx];
        lp_mold_qa_collect_facts(pg, tx, t0, hw, mold_fw, has_fw,
                                 wscope, nwscope, scoped,
                                 vmap, max_vocab, seeded_count, n_seed_anchors,
                                 seed_langs, def_src, touched_claims, attr_dst,
                                 &qa_facts, &n_qa_facts);
        /* Seed punctuation & low-weight UPOS grammatical framing tokens AFTER anchor expansion
         * so function words ("the", "is", "of", "What") are tokenized cleanly without triggering
         * hop-0 hub expansion over millions of grammatical claims. */
        if (mold_mode == LP_MOLD_MODE_QA) {
            /* Add top-384 highest-frequency surface framing words from the seed language's own
             * trajectories FIRST (guarantees the/a/is/of/for/in/to/by in any seed language), then
             * punctuation + top-256 confidence-ranked PronType=Int interrogatives (What/Who/Where/How). */
            if (qa_traj_freq && lp_idmap_count(qa_traj_freq) > 0) {
                size_t ntf = lp_idmap_count(qa_traj_freq);
                const lp_id *tfk = lp_idmap_keys(qa_traj_freq);
                typedef struct { lp_id id; uint32_t cnt; } TfSlot;
                TfSlot *slots = malloc(sizeof(TfSlot) * ntf);
                for (size_t i = 0; i < ntf; i++) {
                    slots[i] = (TfSlot){ tfk[i], *(const uint32_t *)lp_idmap_at(qa_traj_freq, i) };
                }
                size_t want = ntf < 384u ? ntf : 384u;
                for (size_t i = 0; i < want && lp_idmap_count(vmap) < max_vocab; i++) {
                    size_t best = i;
                    for (size_t j = i + 1u; j < ntf; j++) {
                        if (slots[j].cnt > slots[best].cnt) best = j;
                    }
                    if (best != i) { TfSlot tmp = slots[i]; slots[i] = slots[best]; slots[best] = tmp; }
                    if (lp_idmap_find(vmap, &slots[i].id) < 0) lp_idmap_put(vmap, &slots[i].id, NULL);
                }
                free(slots);
            }
            lp_mold_qa_seed_framing(pg, tx, mold_fw, has_fw, vmap, max_vocab);
        }
    }
    if (qa_traj_freq) lp_idmap_free(qa_traj_freq);

    size_t nv = lp_idmap_count(vmap);
    if (nv <= seeded_count) {
        for (size_t p = 0; p < rs.n_planes; p++) lp_mold_eb_free(&ebufs[p]);
        free(ebufs); lp_idmap_free(unary_feats); lp_idmap_free(touched_claims); lp_idmap_free(seed_langs);
        if (t1_cache) lp_idmap_free(t1_cache);
        for (size_t si = 0; si < seeded_count; si++) free(seeded_strs[si]);
        free(seeded_strs); lp_idmap_free(vmap); free(loaded_recipe); free(mold_fw); lp_text_free(tx);
        out->status_code = 1;
        snprintf(out->error, sizeof out->error, "mold export found zero vocabulary entities in scope");
        return 1;
    }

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

    if (!is_qa_mode) {
    for (size_t p = 0; p < rs.n_planes; p++) {
        if (rs.planes[p].kind == LP_MOLD_PLANE_METRIC)
            lp_mold_build_metric_plane(&ebufs[p], rs.planes[p].subtype, t0, (const char *const *)tokens, coords4d, seeded_count, nv);
        if (rs.planes[p].kind == LP_MOLD_PLANE_UNARY)
            ebufs[p].n_features = lp_idmap_count(unary_feats);
    }
    }

    /* Intrinsic UPOS mask plane (entity.mask bits 8..24 Jaccard overlap). */
    if (mask_upos_idx >= 0 && nv > seeded_count + 1u) {
        uint64_t *vmasks = calloc(nv, sizeof(uint64_t));
        uint8_t *vhas = calloc(nv, 1);
        posting_stats_of(pg, token_ids, (int)nv, vmasks, vhas, NULL);
        for (size_t i = seeded_count; i < nv; i++) {
            uint32_t mi = vhas[i] ? (uint32_t)((vmasks[i] >> 8) & 0x1FFFFu) : 0u;
            if (!mi) continue;
            int best_j[8]; double best_w[8]; size_t nb = 0;
            for (size_t j = seeded_count; j < nv; j++) {
                if (i == j || !vhas[j]) continue;
                uint32_t mj = (uint32_t)((vmasks[j] >> 8) & 0x1FFFFu);
                if (!mj) continue;
                uint32_t inter = (uint32_t)__builtin_popcount(mi & mj);
                if (!inter) continue;
                uint32_t uni = (uint32_t)__builtin_popcount(mi | mj);
                double jac = uni ? (double)inter / (double)uni : 0.0;
                /* Weight UPOS Jaccard continuously by 4D S3/B4 angular proximity so
                 * identical-UPOS tokens connect to local form neighbors rather than
                 * all collapsing onto the first 8 vocabulary indices. */
                double ang = lp_angle4(coords4d + i * 4u, coords4d + j * 4u);
                double sc = (isfinite(ang) && ang >= 0.0) ? (jac / (1.0 + ang)) : jac;
                if (nb < 8u) { best_j[nb] = (int)j; best_w[nb] = sc; nb++; }
                else {
                    size_t worst = 0;
                    for (size_t k = 1; k < nb; k++) if (best_w[k] < best_w[worst]) worst = k;
                    if (sc > best_w[worst]) { best_j[worst] = (int)j; best_w[worst] = sc; }
                }
            }
            for (size_t k = 0; k < nb; k++)
                lp_mold_eb_push_full(&ebufs[mask_upos_idx], (int)i, best_j[k], best_w[k], NULL, "mask-upos", "mask-upos");
        }
        free(vmasks); free(vhas);
    }

    lp_mold_resolve_claim_attributions(pg, touched_claims, wscope, nwscope, scoped, mold_fw, has_fw, ebufs, rs.n_planes,
                                       qa_facts, &n_qa_facts);

    size_t total_edges = 0;
    for (size_t p = 0; p < rs.n_planes; p++) {
        lp_mold_eb_coalesce(&ebufs[p]);
        total_edges += ebufs[p].n;
    }

    double plane_w[MAX_MOLD_PLANES];
    for (size_t p = 0; p < rs.n_planes; p++)
        plane_w[p] = lp_mold_firmware_plane_weight(mold_fw, has_fw, &rs.planes[p]);

    /* When no explicit layer schedule was supplied, rank non-empty planes by
     * deterministic Gram-Schmidt orthogonal residual novelty weighted by the
     * governing personality firmware's election and planner priorities. */
    if (!rs.has_explicit_layers && rs.n_planes > 1u) {
        enum { SKETCH_D = 64 };
        double *vecs = calloc(rs.n_planes * SKETCH_D, sizeof(double));
        double *basis = calloc(rs.n_planes * SKETCH_D, sizeof(double));
        double *nov = calloc(rs.n_planes, sizeof(double));
        size_t *ord = malloc(rs.n_planes * sizeof(size_t));
        size_t n_active = 0;
        for (size_t p = 0; p < rs.n_planes; p++) {
            if (rs.planes[p].kind == LP_MOLD_PLANE_UNARY || ebufs[p].n == 0) continue;
            double *vp = vecs + p * SKETCH_D;
            for (size_t e = 0; e < ebufs[p].n; e++) {
                uint64_t h = ((uint64_t)(uint32_t)ebufs[p].rows[e] * 0x9E3779B97F4A7C15ULL) ^
                             ((uint64_t)(uint32_t)ebufs[p].cols[e] * 0xBF58476D1CE4E5B9ULL);
                h ^= h >> 30; h *= 0xBF58476D1CE4E5B9ULL; h ^= h >> 27;
                double sgn = (h & 1ULL) ? 1.0 : -1.0;
                vp[(h >> 1) & (SKETCH_D - 1)] += sgn * ebufs[p].weights[e];
            }
            double l2 = 0.0;
            for (int d = 0; d < SKETCH_D; d++) l2 += vp[d] * vp[d];
            l2 = sqrt(l2);
            if (!(l2 > 0.0)) continue;
            for (int d = 0; d < SKETCH_D; d++) vp[d] /= l2;
            ord[n_active++] = p;
        }
        /* Greedy pivoted Gram-Schmidt: pick the highest firmware-weighted orthogonal plane at each step. */
        size_t n_picked = 0;
        size_t *picked = malloc((n_active ? n_active : 1u) * sizeof(size_t));
        uint8_t *used = calloc(rs.n_planes, 1);
        for (size_t step = 0; step < n_active; step++) {
            size_t best_p = SIZE_MAX;
            double best_score = -1.0;
            double best_vec[SKETCH_D];
            for (size_t ai = 0; ai < n_active; ai++) {
                size_t p = ord[ai];
                if (used[p]) continue;
                double tmp[SKETCH_D];
                memcpy(tmp, vecs + p * SKETCH_D, sizeof tmp);
                for (size_t bi = 0; bi < n_picked; bi++) {
                    const double *qb = basis + bi * SKETCH_D;
                    double dot = 0.0;
                    for (int d = 0; d < SKETCH_D; d++) dot += tmp[d] * qb[d];
                    for (int d = 0; d < SKETCH_D; d++) tmp[d] -= dot * qb[d];
                }
                double rn = 0.0;
                for (int d = 0; d < SKETCH_D; d++) rn += tmp[d] * tmp[d];
                rn = sqrt(rn);
                if (rn < 0.05) continue;
                double score = rn * plane_w[p];
                /* On step 0, anchor on trajectory plane so lm_head / sequence continuity stays first. */
                if (step == 0 && p == traj_plane_idx) score = 2.0 * plane_w[p] + 2.0;
                if (score > best_score) {
                    best_score = score;
                    best_p = p;
                    memcpy(best_vec, tmp, sizeof best_vec);
                }
            }
            if (best_p == SIZE_MAX) break;
            used[best_p] = 1;
            nov[best_p] = best_score;
            double bn = 0.0;
            for (int d = 0; d < SKETCH_D; d++) bn += best_vec[d] * best_vec[d];
            bn = sqrt(bn);
            if (bn > 0.0) {
                for (int d = 0; d < SKETCH_D; d++) basis[n_picked * SKETCH_D + d] = best_vec[d] / bn;
            }
            picked[n_picked++] = best_p;
        }
        if (n_picked > 0) {
            /* Altitude-stratify orthogonal planes across transformer layers:
             *   Band 0 (early layers):  form geometry (S3/B4/curve metrics) + syntax masks + precedes
             *   Band 1 (middle layers): lexical/taxonomic relations (IS_SYNONYM_OF/IS_A/HAS_PART/semantic/gapped)
             *   Band 2 (late layers):   multi-hop trajectory continuations, definitions, and full relation stars.
             * Within each band, planes keep their pivoted Gram-Schmidt orthogonal novelty order. */
            size_t bands[3][MAX_MOLD_PLANES];
            size_t nb[3] = { 0, 0, 0 };
            for (size_t i = 0; i < n_picked; i++) {
                size_t p = picked[i];
                int b = 2;
                if (rs.planes[p].kind == LP_MOLD_PLANE_METRIC ||
                    !strcmp(rs.planes[p].subtype, "mask:upos") ||
                    !strcmp(rs.planes[p].subtype, "mask:deprel") ||
                    !strcmp(rs.planes[p].subtype, "precedes")) {
                    b = 0;
                } else if (!strcmp(rs.planes[p].subtype, "IS_SYNONYM_OF") ||
                           !strcmp(rs.planes[p].subtype, "IS_A") ||
                           !strcmp(rs.planes[p].subtype, "HAS_PART") ||
                           !strcmp(rs.planes[p].subtype, "semantic") ||
                           !strcmp(rs.planes[p].subtype, "gapped")) {
                    b = 1;
                }
                bands[b][nb[b]++] = p;
            }
            for (uint32_t L = 0; L < n_layers && L < MAX_MOLD_LAYERS; L++) {
                int target_b = (n_layers <= 1u) ? 2 : (L == 0u ? 0 : (L + 1u == n_layers ? 2 : 1));
                int order_b[3];
                if (target_b == 0) { order_b[0] = 0; order_b[1] = 1; order_b[2] = 2; }
                else if (target_b == 1) { order_b[0] = 1; order_b[1] = 2; order_b[2] = 0; }
                else { order_b[0] = 2; order_b[1] = 1; order_b[2] = 0; }
                size_t layer_pool[MAX_MOLD_PLANES];
                size_t npool = 0;
                for (int oi = 0; oi < 3; oi++) {
                    int b = order_b[oi];
                    for (size_t k = 0; k < nb[b] && npool < MAX_MOLD_PLANES; k++)
                        layer_pool[npool++] = bands[b][k];
                }
                size_t layer_offset = (n_layers > 2u && target_b == 1 && nb[1] > 0) ? ((size_t)(L - 1u) * (size_t)n_heads) : 0u;
                for (uint32_t h = 0; h < n_heads && h < MAX_MOLD_HEADS; h++) {
                    rs.layer_heads[L][h] = layer_pool[(layer_offset + (size_t)h) % npool];
                }
                if (target_b == 0 && mask_upos_idx >= 0 && ebufs[mask_upos_idx].n > 0)
                    rs.layer_ffn[L] = (size_t)mask_upos_idx;
                else if (target_b == 1 && sem_claim_idx >= 0 && ebufs[sem_claim_idx].n > 0)
                    rs.layer_ffn[L] = (size_t)sem_claim_idx;
                else if (target_b == 2 && need_traj && ebufs[traj_plane_idx].n > 0)
                    rs.layer_ffn[L] = traj_plane_idx;
            }
        }
        free(used); free(picked); free(ord); free(nov); free(basis); free(vecs);
    }
    if (total_edges == 0) {
        for (size_t p = 0; p < rs.n_planes; p++) lp_mold_eb_free(&ebufs[p]);
        free(ebufs); lp_idmap_free(unary_feats); lp_idmap_free(touched_claims); lp_idmap_free(seed_langs);
        if (t1_cache) lp_idmap_free(t1_cache);
        for (size_t i = 0; i < nv; i++) free(tokens[i]);
        free(tokens); free(token_ids); free(coords4d);
        for (size_t si = 0; si < seeded_count; si++) free(seeded_strs[si]);
        free(seeded_strs); lp_idmap_free(vmap); free(loaded_recipe); free(mold_fw); lp_text_free(tx);
        out->status_code = 1;
        snprintf(out->error, sizeof out->error, "mold export found zero substrate edges across %zu planes in scope", rs.n_planes);
        return 1;
    }

    if (!rs.has_explicit_layers && (mold_mode == LP_MOLD_MODE_RERANKER || mold_mode == LP_MOLD_MODE_HANDLE) && ebufs[rs.lm_head_plane].n == 0) {
        size_t best_p = traj_plane_idx, best_n = 0;
        for (size_t p = 0; p < rs.n_planes; p++) {
            if (rs.planes[p].kind == LP_MOLD_PLANE_RELATION &&
                strncmp(rs.planes[p].subtype, "mask:", 5) != 0 &&
                ebufs[p].n > best_n) {
                best_n = ebufs[p].n;
                best_p = p;
            }
        }
        rs.lm_head_plane = best_p;
    }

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
        mplanes[p].plane_weight = plane_w[p];
    }

    LpMoldLayerSpec *mlayers = calloc(n_layers, sizeof(LpMoldLayerSpec));
    for (uint32_t L = 0; L < n_layers; L++) {
        mlayers[L].n_heads = n_heads;
        mlayers[L].n_kv_heads = n_kv_heads;
        mlayers[L].head_planes = rs.layer_heads[L];
        mlayers[L].ffn_plane = rs.layer_ffn[L];
    }

    if (auto_hidden) {
        size_t active_n = nv > seeded_count ? (nv - seeded_count) : 0;
        if (active_n<MOLD_PROFILE_AUTO_WIDTH_FLOOR) active_n=MOLD_PROFILE_AUTO_WIDTH_FLOOR;
        uint32_t align = n_heads * 2u;
        uint32_t want_d = (uint32_t)(((active_n + align - 1u) / align) * align);
        if (want_d > (uint32_t)nv) want_d = (uint32_t)((nv / align) * align);
        if (want_d < align) want_d = align;
        hidden_dim = want_d;
    }
    if (!ffn_dim) ffn_dim = hidden_dim * MOLD_PROFILE_FFN_MULTIPLIER;

    double *qa_sal = NULL;
    if (is_qa_mode) {
        qa_sal = lp_mold_qa_compute_salience(pg, hw, mold_fw, has_fw,
                                             token_ids, (const char *const *)tokens, nv,
                                             1u, nv > 2u ? 2u : 0u);
    }

    double fw_bin_pw = (sem_claim_idx >= 0 && (size_t)sem_claim_idx < rs.n_planes) ? plane_w[sem_claim_idx] : 1.0;
    double fw_def_pw = (def_plane_idx >= 0 && (size_t)def_plane_idx < rs.n_planes) ? plane_w[def_plane_idx] : 1.0;
    const char *mname = (req->model_name && *req->model_name) ? req->model_name : (rs.name[0] ? rs.name : "laplace-molded");
    LpMoldSpec spec = {
        .name = mname, .out_path = req->out_path, .n_vocab = nv,
        .tokens = (const char **)tokens, .token_ids = token_ids, .coords4d = coords4d,
        .bos_id = 1, .eos_id = nv > 2 ? 2 : 0,
        .hidden_dim = hidden_dim, .n_layers = n_layers, .n_heads = n_heads, .n_kv_heads = n_kv_heads, .ffn_dim = ffn_dim,
        .rms_eps = rs.rms_eps, .rope_base = rs.rope_base, .f16_weights = req->f16_weights, .format = req->format,
        .tied_embeddings = tied_emb, .n_planes = rs.n_planes, .planes = mplanes, .layer_specs = mlayers,
        .lm_head_plane = rs.lm_head_plane, .lm_head_set_mode = rs.lm_head_set_mode,
        .lm_head_max_outside_prob = rs.lm_head_max_outside_prob, .mode = mode_name,
        .token_salience = qa_sal, .facts = qa_facts, .n_facts = n_qa_facts,
        .firmware_id = has_fw ? fw_id_hex : NULL,
        .firmware_name = (has_fw && fw_name_base && *fw_name_base) ? fw_name_base : NULL,
        .fw_lambda = has_fw ? mold_fw->lambda : 0.0,
        .fw_salience_floor = has_fw ? mold_fw->salience_floor : 0.0,
        .fw_enough = has_fw ? mold_fw->enough : 0.0,
        .fw_bin_plane_w = fw_bin_pw,
        .fw_def_plane_w = fw_def_pw
    };

    int rc = is_qa_mode ? lp_mold_export_qa(&spec) : lp_mold_export(&spec);
    free(qa_sal);
    free(qa_facts);

    free(mlayers); free(mplanes);
    for (size_t p = 0; p < rs.n_planes; p++) lp_mold_eb_free(&ebufs[p]);
    free(ebufs);
    lp_idmap_free(unary_feats); lp_idmap_free(touched_claims); lp_idmap_free(seed_langs);
    if (t1_cache) lp_idmap_free(t1_cache);
    for (size_t i = 0; i < nv; i++) free(tokens[i]);
    free(tokens); free(token_ids); free(coords4d);
    for (size_t si = 0; si < seeded_count; si++) free(seeded_strs[si]);
    free(seeded_strs);
    lp_idmap_free(vmap);
    free(loaded_recipe); free(mold_fw); lp_text_free(tx);

    out->status_code = rc;
    out->n_vocab = (uint32_t)nv;
    out->n_edges = (uint32_t)total_edges;
    out->hidden_dim = hidden_dim;
    out->raw_weight_bytes_retained = 0;
    snprintf(out->out_path, sizeof out->out_path, "%s", req->out_path);
    if (rc) snprintf(out->error, sizeof out->error, "lp_mold_export failed (rc=%d)", rc);
    return rc;
}
